# Automated Architecture-Boundary Verification
#
# Enforces the strict acyclic DAG and Headless Core isolation rules:
#   - Headless Core targets (pike_support, pike_config, pike_ai, pike_tools,
#     pike_session) must NEVER link or depend on any frontend or TUI target.
#   - Lower core layers must never depend on higher core layers.
#   - Frontend sublayers (runtime, cli, tui) remain acyclic and decoupled.

function(_pike_collect_link_closure target out_visited_var out_edges_var)
  if(NOT TARGET "${target}")
    return()
  endif()

  set(visited "${${out_visited_var}}")
  if("${target}" IN_LIST visited)
    return()
  endif()
  list(APPEND visited "${target}")

  set(raw_deps "")
  get_target_property(target_type "${target}" TYPE)
  if(NOT "${target_type}" STREQUAL "INTERFACE_LIBRARY")
    get_target_property(ll "${target}" LINK_LIBRARIES)
    if(ll)
      list(APPEND raw_deps ${ll})
    endif()
  endif()
  get_target_property(ill "${target}" INTERFACE_LINK_LIBRARIES)
  if(ill)
    list(APPEND raw_deps ${ill})
  endif()
  get_target_property(manual_deps "${target}" MANUALLY_ADDED_DEPENDENCIES)
  if(manual_deps)
    list(APPEND raw_deps ${manual_deps})
  endif()

  set(edges "${${out_edges_var}}")
  foreach(dep IN LISTS raw_deps)
    # Conservatively inspect all target names in generator expressions, including
    # branches inactive in this configuration, so they cannot hide dependencies.
    if(TARGET "${dep}")
      set(candidates "${dep}")
    elseif(dep MATCHES "\\$<")
      string(REGEX MATCHALL "[A-Za-z_][A-Za-z0-9_.+-]*(::[A-Za-z0-9_.+-]+)?" candidates "${dep}")
    else()
      set(candidates "")
    endif()
    foreach(candidate IN LISTS candidates)
      if(TARGET "${candidate}")
        list(APPEND edges "${target} -> ${candidate}")
        _pike_collect_link_closure("${candidate}" visited edges)
      endif()
    endforeach()
  endforeach()

  set(${out_visited_var} "${visited}" PARENT_SCOPE)
  set(${out_edges_var} "${edges}" PARENT_SCOPE)
endfunction()

function(pike_verify_architecture_boundaries)
  cmake_parse_arguments(ARG "" "OUTPUT_GRAPH" "" ${ARGN})

  set(headless_core_targets
    pike_support
    pike_config
    pike_ai
    pike_tools
    pike_session
  )

  # Canonical direct layer allowlist (kept mechanically in sync with
  # `LAYER_ALLOWED_PIKE_SUBDIRS` in `scripts/check_architecture_rules.py`).
  set(_allowed_pike_support "")
  set(_allowed_pike_config pike_support)
  set(_allowed_pike_ai pike_support pike_config)
  set(_allowed_pike_tools pike_support pike_config pike_ai)
  set(_allowed_pike_session pike_support pike_config pike_ai pike_tools)
  set(_allowed_pike_frontend pike_support pike_config pike_ai pike_tools pike_session)
  set(_allowed_pike_cli pike_support pike_config pike_ai pike_tools pike_session pike_frontend)
  set(_allowed_pike_tui pike_support pike_config pike_ai pike_tools pike_session pike_frontend)

  set(all_layer_targets
    pike_support
    pike_config
    pike_ai
    pike_tools
    pike_session
    pike_frontend
    pike_cli
    pike_tui
  )

  # Compute transitive allowed core closures from the direct allowlist above so
  # indirect links through private implementation dependencies stay permitted
  # while direct links remain strictly checked against `_allowed_<target>`.
  foreach(layer_target IN LISTS all_layer_targets)
    set(_allowed_closure_${layer_target} "")
    set(_queue ${_allowed_${layer_target}})
    while(_queue)
      list(POP_FRONT _queue _item)
      if(NOT "${_item}" IN_LIST _allowed_closure_${layer_target})
        list(APPEND _allowed_closure_${layer_target} "${_item}")
        foreach(_next IN LISTS _allowed_${_item})
          if(NOT "${_next}" IN_LIST _allowed_closure_${layer_target})
            list(APPEND _queue "${_next}")
          endif()
        endforeach()
      endif()
    endwhile()
  endforeach()

  set(all_graph_lines "")
  set(violations "")

  foreach(core_target IN LISTS headless_core_targets)
    if(NOT TARGET "${core_target}")
      continue()
    endif()

    set(visited "")
    set(edges "")
    _pike_collect_link_closure("${core_target}" visited edges)

    foreach(edge IN LISTS edges)
      list(APPEND all_graph_lines "${edge}")
      if(edge MATCHES "^${core_target} -> ([^ ]+)$")
        set(_direct_dep "${CMAKE_MATCH_1}")
        if("${_direct_dep}" IN_LIST all_layer_targets AND
           NOT "${_direct_dep}" IN_LIST _allowed_${core_target})
          list(APPEND violations
            "Direct layering violation: '${core_target}' must not directly link '${_direct_dep}'"
          )
        endif()
      endif()
    endforeach()

    foreach(dep IN LISTS visited)
      if("${dep}" STREQUAL "${core_target}")
        continue()
      endif()

      # Rule 1: Headless Core must never depend on any frontend or TUI target.
      if(dep MATCHES "tui" OR dep MATCHES "^pike_(frontend|cli)$" OR dep MATCHES "^(md4c|utf8proc)$")
        list(APPEND violations
          "Headless Core target '${core_target}' transitively depends on forbidden frontend/TUI target '${dep}'"
        )
      endif()

      # Rule 2: Strict acyclic core DAG (lower layers cannot depend on upper layers).
      if("${dep}" IN_LIST headless_core_targets)
        if(NOT "${dep}" IN_LIST _allowed_closure_${core_target})
          list(APPEND violations
            "Layering violation: '${core_target}' must not depend on '${dep}'"
          )
        endif()
      endif()
    endforeach()
  endforeach()

  # Rule 2b: `pike_ai` links `pike_config` strictly PRIVATE (never PUBLIC or
  # INTERFACE). For STATIC targets, CMake records PRIVATE links as
  # `$<LINK_ONLY:pike_config>` in INTERFACE_LINK_LIBRARIES while PUBLIC/INTERFACE
  # links appear unwrapped as `pike_config`.
  if(TARGET pike_ai)
    get_target_property(_ai_iface_links pike_ai INTERFACE_LINK_LIBRARIES)
    if(_ai_iface_links)
      foreach(_dep IN LISTS _ai_iface_links)
        if("${_dep}" STREQUAL "$<LINK_ONLY:pike_config>")
          continue()
        endif()
        if("${_dep}" STREQUAL "pike_config" OR
           _dep MATCHES "(^|[^A-Za-z0-9_])pike_config([^A-Za-z0-9_]|$)")
          list(APPEND violations
            "Public interface violation: 'pike_ai' must link 'pike_config' strictly PRIVATE (not PUBLIC/INTERFACE)"
          )
        endif()
      endforeach()
    endif()
  endif()

  # Rule 3: Frontend sublayer isolation + direct allowlist + graph recording.
  foreach(fe_target IN ITEMS pike_frontend pike_cli pike_tui pike pike_tests)
    if(TARGET "${fe_target}")
      set(fe_visited "")
      set(fe_edges "")
      _pike_collect_link_closure("${fe_target}" fe_visited fe_edges)
      foreach(edge IN LISTS fe_edges)
        list(APPEND all_graph_lines "${edge}")
        if(DEFINED _allowed_${fe_target} AND
           edge MATCHES "^${fe_target} -> ([^ ]+)$")
          set(_direct_dep "${CMAKE_MATCH_1}")
          if("${_direct_dep}" IN_LIST all_layer_targets AND
             NOT "${_direct_dep}" IN_LIST _allowed_${fe_target})
            list(APPEND violations
              "Direct layering violation: '${fe_target}' must not directly link '${_direct_dep}'"
            )
          endif()
        endif()
      endforeach()
      foreach(dep IN LISTS fe_visited)
        if("${dep}" STREQUAL "${fe_target}")
          continue()
        endif()
        if(DEFINED _allowed_closure_${fe_target} AND
           "${dep}" IN_LIST all_layer_targets)
          if(NOT "${dep}" IN_LIST _allowed_closure_${fe_target})
            list(APPEND violations
              "Layering violation: '${fe_target}' must not depend on '${dep}'"
            )
          endif()
        endif()
        if(("${fe_target}" STREQUAL "pike_frontend" OR "${fe_target}" STREQUAL "pike_cli") AND
           dep MATCHES "^(md4c|utf8proc)$")
          list(APPEND violations
            "Layering violation: '${fe_target}' must not depend on '${dep}'"
          )
        endif()
      endforeach()
    endif()
  endforeach()

  if(ARG_OUTPUT_GRAPH)
    list(REMOVE_DUPLICATES all_graph_lines)
    list(SORT all_graph_lines)
    string(JOIN "\n" graph_content ${all_graph_lines})
    if(NOT "${graph_content}" STREQUAL "")
      string(APPEND graph_content "\n")
    endif()
    file(WRITE "${ARG_OUTPUT_GRAPH}" "${graph_content}")
  endif()

  if(violations)
    string(JOIN "\n  - " msg ${violations})
    message(FATAL_ERROR "Architecture boundary check failed:\n  - ${msg}")
  endif()
endfunction()
