cmake_minimum_required(VERSION 3.25)

# Must be set before project() so compiler checks and targets use ccache.
find_program(PIKE_CCACHE_PROGRAM ccache)
if(PIKE_CCACHE_PROGRAM)
  if(NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${PIKE_CCACHE_PROGRAM}")
  endif()
  if(NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${PIKE_CCACHE_PROGRAM}")
  endif()
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

project(pike VERSION 0.1.0 LANGUAGES C CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "pike only supports Linux (found CMAKE_SYSTEM_NAME='${CMAKE_SYSTEM_NAME}')")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- Sanitizer builds (opt-in; CI 'sanitize' job runs ASan + UBSan) ----
# Modeled on kotatsu's KOTATSU_SANITIZE_* options: global flags, so every
# target is instrumented, including FetchContent dependencies and the test
# binary, and cross-boundary accesses in the QuickJS / C seams are
# caught too. Both default OFF and add nothing to the unsanitized build.
option(PIKE_SANITIZE_ADDRESS "Compile and link all targets with AddressSanitizer" OFF)
option(PIKE_SANITIZE_UNDEFINED
  "Compile all targets with UndefinedBehaviorSanitizer, aborting on findings" OFF)

set(pike_sanitize_compile_flags "")
set(pike_sanitize_link_flags "")
if(PIKE_SANITIZE_ADDRESS)
  # ASan halts on reports by default; the explicit -fno-sanitize-recover keeps
  # that true even if a future compiler default flips to recover mode.
  list(APPEND pike_sanitize_compile_flags
    -fsanitize=address
    -fno-sanitize-recover=address
  )
  list(APPEND pike_sanitize_link_flags -fsanitize=address)
endif()
if(PIKE_SANITIZE_UNDEFINED)
  # Abort on the first UB finding instead of printing and continuing: a
  # report the suite survives would pass unseen in a green job.
  list(APPEND pike_sanitize_compile_flags
    -fsanitize=undefined
    -fno-sanitize-recover=undefined
  )
  list(APPEND pike_sanitize_link_flags -fsanitize=undefined)
endif()
if(pike_sanitize_compile_flags)
  # Readable frames in sanitizer reports.
  list(APPEND pike_sanitize_compile_flags -fno-omit-frame-pointer)
  add_compile_options(${pike_sanitize_compile_flags})
  add_link_options(${pike_sanitize_link_flags})
endif()

include(cmake/CompilerOptions.cmake)
include(cmake/Dependencies.cmake)
include(cmake/ArchitectureBoundary.cmake)

# ---- Core Support Library (pike_support) ----
add_library(pike_support STATIC
  src/support/Result.cpp
  src/support/EventLoop.cpp
  src/support/ProcDriver.cpp
  src/support/CurlDriver.cpp
  src/support/HttpClient.cpp
  src/support/ImageUtils.cpp
)
target_include_directories(pike_support
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(pike_support
  PUBLIC
    absl::inlined_vector
    pike_compile_options
  PRIVATE
    CURL::libcurl
)

# ---- Configuration & Resource Layer (pike_config): Agent Dir, settings, trust, context, skills, prompts ----
add_library(pike_config STATIC
  src/config/AgentPaths.cpp
  src/config/Frontmatter.cpp
  src/config/Settings.cpp
  src/config/ProjectTrust.cpp
  src/config/Skills.cpp
  src/config/PromptTemplates.cpp
  src/config/ContextFiles.cpp
  src/config/ResourceLoader.cpp
)
target_include_directories(pike_config
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(pike_config
  PUBLIC
    pike_support
    pike_compile_options
  PRIVATE
    glaze::glaze
)

# ---- AI Layer (pike_ai): product-neutral inference types, SSE parsing, adapters ----
add_library(pike_ai STATIC
  src/ai/SseParser.cpp
  src/ai/OpenAiStreamDecoder.cpp
  src/ai/MockAdapter.cpp
  src/ai/MagpieCatalog.cpp
  src/ai/MagpieRequestEncoding.cpp
  src/ai/MagpieGateway.cpp
  src/ai/ModelResolver.cpp
)
target_include_directories(pike_ai
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ai
)
target_link_libraries(pike_ai
  PUBLIC
    pike_support
    pike_compile_options
  PRIVATE
    glaze::glaze
)

# ---- Tools Layer (pike_tools): five-stage Tool Pipeline, built-in tools ----
add_library(pike_tools STATIC
  src/tools/ToolPipeline.cpp
  src/tools/ToolPipelineCodemode.cpp
  src/tools/ToolWireSchemas.cpp
  src/tools/BashOutput.cpp
  src/tools/UnifiedDiff.cpp
  src/tools/BuiltinFileTools.cpp
  src/tools/ToolSearchRanker.cpp
  src/tools/BuiltinSearchTools.cpp
  src/tools/CodemodeJsMarshalling.cpp
  src/tools/CodemodeHostBindings.cpp
  src/tools/CodemodeSandbox.cpp
  src/tools/McpProtocol.cpp
  src/tools/McpPeer.cpp
  src/tools/McpStdioClient.cpp
  src/tools/McpStdioRecorder.cpp
  src/tools/McpToolSource.cpp
  src/tools/McpHttpClient.cpp
  src/tools/McpConfig.cpp
  src/tools/McpCredentialStore.cpp
  src/tools/McpOAuthPkce.cpp
  src/tools/McpOAuthLoopback.cpp
  src/tools/McpOAuth.cpp
  src/tools/McpHost.cpp
)
target_include_directories(pike_tools
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/tools
)
target_link_libraries(pike_tools
  PUBLIC
    pike_ai
    pike_config
    pike_support
    pike_compile_options
  PRIVATE
    glaze::glaze
    qjs
)

# ---- Session Layer (pike_session): conversation records, context compilation ----
add_library(pike_session STATIC
  src/session/CodemodeStoreState.cpp
  src/session/ConversationRecord.cpp
  src/session/ConversationHistory.cpp
  src/session/JournalParser.cpp
  src/session/JournalSerializer.cpp
  src/session/JournalWriter.cpp
  src/session/SessionDirectory.cpp
  src/session/SessionHtmlExport.cpp
  src/session/ContextWindow.cpp
  src/session/ContextCompiler.cpp
  src/session/ContextCompaction.cpp
  src/session/CompactionRunner.cpp
  src/session/PromptRun.cpp
  src/session/ReadModel.cpp
  src/session/ReadModelBroker.cpp
  src/session/SessionCoordinator.cpp
  src/session/SessionLifecycleOps.cpp
  src/session/SessionResourceSync.cpp
  src/session/RunOutcome.cpp
)
target_include_directories(pike_session
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/session
)
target_link_libraries(pike_session
  PUBLIC
    pike_ai
    pike_config
    pike_tools
    absl::inlined_vector
    pike_compile_options
  PRIVATE
    glaze::glaze
)

# ---- Shared Frontend Runtime (pike_frontend_runtime) ----
add_library(pike_frontend_runtime STATIC
  src/frontend/FrontendRuntime.cpp
)
target_include_directories(pike_frontend_runtime
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(pike_frontend_runtime
  PUBLIC
    pike_session
    pike_support
    pike_compile_options
)

# ---- Frontend CLI Library (pike_frontend_cli) ----
add_library(pike_frontend_cli STATIC
  src/frontend/cli/CliApp.cpp
  src/frontend/cli/JsonProjection.cpp
  src/frontend/cli/ListModelsCommand.cpp
  src/frontend/cli/McpCommand.cpp
  src/frontend/cli/PrintMode.cpp
  src/frontend/cli/RpcMode.cpp
  src/frontend/cli/RpcSessionDriver.cpp
)
target_include_directories(pike_frontend_cli
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/cli
)
target_link_libraries(pike_frontend_cli
  PUBLIC
    pike_frontend_runtime
    pike_session
    pike_support
    pike_compile_options
  PRIVATE
    glaze::glaze
)
target_compile_definitions(pike_frontend_cli
  PRIVATE
    PIKE_VERSION_STRING="${PROJECT_VERSION}"
)

# ---- Frontend TUI Library (pike_frontend_tui) ----
# ADR-0010: exception-free line-buffered differential terminal renderer
# supporting Fullscreen Mode (default) and Main-Screen Mode, themes,
# keybindings, overlays, and inline images.
add_library(pike_frontend_tui STATIC
  src/frontend/tui/Completion.cpp
  src/frontend/tui/DifferentialRenderer.cpp
  src/frontend/tui/GitStatus.cpp
  src/frontend/tui/InlineImage.cpp
  src/frontend/tui/InputHistory.cpp
  src/frontend/tui/KeepAwake.cpp
  src/frontend/tui/Keybindings.cpp
  src/frontend/tui/MarkdownRenderer.cpp
  src/frontend/tui/OverlayController.cpp
  src/frontend/tui/PromptEditor.cpp
  src/frontend/tui/SelectorOverlays.cpp
  src/frontend/tui/SessionOverlay.cpp
  src/frontend/tui/SettingsOverlay.cpp
  src/frontend/tui/StartupHeader.cpp
  src/frontend/tui/TerminalCapabilities.cpp
  src/frontend/tui/TerminalInput.cpp
  src/frontend/tui/TerminalSanitize.cpp
  src/frontend/tui/TerminalSession.cpp
  src/frontend/tui/TextLayout.cpp
  src/frontend/tui/Theme.cpp
  src/frontend/tui/ToolRenderers.cpp
  src/frontend/tui/TranscriptView.cpp
  src/frontend/tui/TreeOverlay.cpp
  src/frontend/tui/TuiApp.cpp
  src/frontend/tui/TuiCommands.cpp
  src/frontend/tui/TuiController.cpp
  src/frontend/tui/TuiNavigation.cpp
  src/frontend/tui/TuiRender.cpp
)
target_include_directories(pike_frontend_tui
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/tui
)
target_link_libraries(pike_frontend_tui
  PUBLIC
    pike_frontend_runtime
    pike_session
    pike_support
    pike_compile_options
  PRIVATE
    glaze::glaze
    md4c
    utf8proc
)
target_compile_definitions(pike_frontend_tui
  PRIVATE
    PIKE_VERSION_STRING="${PROJECT_VERSION}"
)

# ---- Runtime Executable (pike) ----
add_executable(pike
  src/app/main.cpp
)
target_link_libraries(pike
  PRIVATE
    pike_frontend_cli
    pike_frontend_tui
    pike_support
    pike_compile_options
)

# ---- Deterministic MCP fixture servers (test fixture subprocesses) ----
add_executable(pike_fake_mcp_server
  tests/support/FakeMcpServer.cpp
)
add_executable(pike_fake_mcp_http_server
  tests/support/FakeMcpHttpServer.cpp
)

# ---- Single Test Executable (pike_tests) ----
add_executable(pike_tests
  tests/test_main.cpp
  tests/support/ResultTest.cpp
  tests/support/EventLoopTest.cpp
  tests/support/ProcDriverTest.cpp
  tests/support/BoundaryTest.cpp
  tests/support/CurlDriverTest.cpp
  tests/support/HttpClientTest.cpp
  tests/config/ConfigModuleTest.cpp
  tests/cli/CliAppTest.cpp
  tests/cli/FrontendRuntimeTest.cpp
  tests/cli/RpcSessionDriverTest.cpp
  tests/cli/MachineModesE2ETest.cpp
  tests/cli/PrintModeE2ETest.cpp
  tests/cli/ModelsCommandE2ETest.cpp
  tests/ai/SseParserTest.cpp
  tests/ai/OpenAiStreamDecoderTest.cpp
  tests/ai/MockAdapterTest.cpp
  tests/ai/MagpieGatewayTest.cpp
  tests/ai/ModelResolverTest.cpp
  tests/session/ContextCompilerTest.cpp
  tests/session/ConversationHistoryTest.cpp
  tests/session/JournalWriterTest.cpp
  tests/session/PromptRunTest.cpp
  tests/session/ReadModelTest.cpp
  tests/session/SessionCoordinatorTest.cpp
  tests/session/RunOutcomeTest.cpp
  tests/session/ContextCompactionTest.cpp
  tests/session/CompactionExperienceTest.cpp
  tests/session/PromptRunRecoveryTest.cpp
  tests/session/PromptQueueTest.cpp
  tests/session/QueueCompactionIntegrationTest.cpp
  tests/cli/SessionResumeE2ETest.cpp
  tests/tui/TerminalInputTest.cpp
  tests/tui/TerminalSanitizeTest.cpp
  tests/tui/PromptEditorTest.cpp
  tests/tui/InputHistoryTest.cpp
  tests/tui/ClipboardPasteTest.cpp
  tests/tui/CompletionTest.cpp
  tests/tui/DifferentialRendererTest.cpp
  tests/tui/KeepAwakeAndNotifyTest.cpp
  tests/tui/SessionOverlayTest.cpp
  tests/tui/SettingsAndSelectorsTest.cpp
  tests/tui/ThemeAndKeybindingsTest.cpp
  tests/tui/ToolRenderersTest.cpp
  tests/tui/GitStatusTest.cpp
  tests/tui/StartupHeaderTest.cpp
  tests/tui/TreeOverlayTest.cpp
  tests/tui/TuiControllerTest.cpp
  tests/tui/TuiE2ETest.cpp
  tests/tools/BashOutputTest.cpp
  tests/tools/UnifiedDiffTest.cpp
  tests/tools/ToolPipelineTest.cpp
  tests/tools/CodemodeSandboxTest.cpp
  tests/tools/McpProtocolTest.cpp
  tests/tools/McpPeerTest.cpp
  tests/tools/McpStdioClientTest.cpp
  tests/tools/McpStdioRecordingTest.cpp
  tests/tools/McpConfigTest.cpp
  tests/tools/McpOAuthSessionTest.cpp
  tests/tools/McpHttpClientTest.cpp
  tests/tools/McpHostTest.cpp
)
target_include_directories(pike_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/support
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli
    ${CMAKE_CURRENT_SOURCE_DIR}/src/session
    ${CMAKE_CURRENT_SOURCE_DIR}/src/tools
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/cli
    ${CMAKE_CURRENT_SOURCE_DIR}/src/frontend/tui
)
find_library(PIKE_UTIL_LIBRARY util REQUIRED)
target_link_libraries(pike_tests
  PRIVATE
    pike_support
    pike_config
    pike_frontend_cli
    pike_frontend_tui
    pike_ai
    pike_tools
    pike_session
    glaze::glaze
    doctest::doctest
    pike_compile_options
    ${PIKE_UTIL_LIBRARY}
)

# ---- Automated Architecture Boundary Verification ----
pike_verify_architecture_boundaries(
  OUTPUT_GRAPH "${CMAKE_BINARY_DIR}/pike_target_graph.txt"
)
target_compile_definitions(pike_tests
  PRIVATE
    DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS
    PIKE_TARGET_GRAPH_PATH="${CMAKE_BINARY_DIR}/pike_target_graph.txt"
    PIKE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    PIKE_E2E_PIKE_BIN="$<TARGET_FILE:pike>"
    PIKE_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures"
    PIKE_FAKE_MCP_SERVER_BIN="$<TARGET_FILE:pike_fake_mcp_server>"
    PIKE_FAKE_MCP_HTTP_SERVER_BIN="$<TARGET_FILE:pike_fake_mcp_http_server>"
)
# Note: Keep pike_tests decoupled from pike and the fake MCP fixture servers
# (no add_dependencies(pike_tests ...)). That lets `--target pike_tests` skip
# relinking `pike` during unit-only L1 runs (scripts/check.sh builds the needed
# runtime binaries whenever matched test cases reference PIKE_E2E_PIKE_BIN or
# PIKE_FAKE_MCP_*_BIN), and allows default `cmake --build` to link `pike` and
# `pike_tests` in parallel.
