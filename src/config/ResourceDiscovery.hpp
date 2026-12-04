#pragma once

#include "ConfigUtil.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/Skills.hpp"

#include <cstddef>
#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::config::detail {

struct DiscoverySourceDir {
  std::string path{};
  ResourceScope scope{ResourceScope::kUser};
};

struct DiscoveryRequest {
  std::string_view cwd{};
  bool include_defaults{true};
  std::vector<DiscoverySourceDir> default_dirs{};
  std::span<const std::string> settings_paths{};
  std::span<const std::string> explicit_paths{};
};

template <typename T>
struct NamedResourceSpec {
  std::string_view scope{};
  std::string_view file_extension{};
  std::string_view missing_message{};
  std::string_view invalid_file_message{};
  std::string_view collision_name_prefix{};
  bool dedup_real_paths{false};
  void (*load_file)(const std::string& file_path, ResourceScope scope,
                    std::vector<T>& items_out,
                    std::vector<ResourceDiagnostic>& diags_out){nullptr};
  // When null, scans non-hidden regular files ending with `file_extension`.
  void (*scan_dir)(const std::string& dir, ResourceScope scope,
                   std::vector<T>& items_out,
                   std::vector<ResourceDiagnostic>& diags_out){nullptr};
};

template <typename T>
void ScanFlatResourceDir(const std::string& dir, ResourceScope scope,
                         const NamedResourceSpec<T>& spec,
                         std::vector<T>& items_out,
                         std::vector<ResourceDiagnostic>& diags_out) {
  namespace fs = std::filesystem;
  std::error_code ec;
  for (const fs::directory_entry& entry : ReadSortedDirEntries(dir)) {
    const std::string fname = entry.path().filename().string();
    if (fname.empty() || fname.front() == '.' ||
        !fname.ends_with(spec.file_extension)) {
      continue;
    }
    ec.clear();
    if (fs::is_regular_file(entry.path(), ec) && !ec) {
      spec.load_file(entry.path().string(), scope, items_out, diags_out);
    }
  }
}

template <typename T>
void DiscoverNamedResources(const DiscoveryRequest& req,
                            const NamedResourceSpec<T>& spec,
                            std::vector<T>& items_out,
                            std::vector<ResourceDiagnostic>& diagnostics_out) {
  namespace fs = std::filesystem;
  const std::string resolved_cwd = ResolvePath(req.cwd);

  std::unordered_map<std::string, std::size_t> by_name;
  std::set<std::string> seen_real_paths;
  std::vector<ResourceDiagnostic> collisions;

  auto collect = [&](const auto& loader) {
    std::vector<T> loaded;
    std::vector<ResourceDiagnostic> diags;
    loader(loaded, diags);
    for (auto& d : diags) {
      diagnostics_out.push_back(std::move(d));
    }
    for (T& item : loaded) {
      std::string real_path;
      if (spec.dedup_real_paths) {
        real_path = CanonicalizePath(item.file_path);
        if (seen_real_paths.contains(real_path)) {
          continue;
        }
      }
      if (const auto it = by_name.find(item.name); it != by_name.end()) {
        collisions.push_back({
            .severity = DiagnosticSeverity::kCollision,
            .scope = std::string{spec.scope},
            .path = item.file_path,
            .message = "name \"" + std::string{spec.collision_name_prefix} +
                       item.name + "\" collision",
            .collision =
                ResourceCollision{
                    .resource_type = std::string{spec.scope},
                    .name = item.name,
                    .winner_path = items_out[it->second].file_path,
                    .loser_path = item.file_path,
                },
        });
      } else {
        if (spec.dedup_real_paths) {
          seen_real_paths.insert(std::move(real_path));
        }
        by_name[item.name] = items_out.size();
        items_out.push_back(std::move(item));
      }
    }
  };

  auto scan_dir = [&](const std::string& dir, ResourceScope scope) {
    collect([&](std::vector<T>& out, std::vector<ResourceDiagnostic>& diags) {
      if (spec.scan_dir != nullptr) {
        spec.scan_dir(dir, scope, out, diags);
      } else {
        ScanFlatResourceDir(dir, scope, spec, out, diags);
      }
    });
  };

  auto load_path_entry = [&](std::string_view raw_path, ResourceScope scope,
                             DiagnosticSeverity missing_severity) {
    const std::string resolved = ResolvePath(TrimAscii(raw_path), resolved_cwd);
    std::error_code ec;
    if (!fs::exists(fs::path{resolved}, ec) || ec) {
      diagnostics_out.push_back({.severity = missing_severity,
                                 .scope = std::string{spec.scope},
                                 .path = resolved,
                                 .message = std::string{spec.missing_message}});
      return;
    }
    if (fs::is_directory(fs::path{resolved}, ec) && !ec) {
      scan_dir(resolved, scope);
      return;
    }
    ec.clear();
    if (fs::is_regular_file(fs::path{resolved}, ec) && !ec &&
        resolved.ends_with(spec.file_extension)) {
      collect([&](std::vector<T>& out, std::vector<ResourceDiagnostic>& diags) {
        spec.load_file(resolved, scope, out, diags);
      });
      return;
    }
    diagnostics_out.push_back(
        {.severity = DiagnosticSeverity::kWarning,
         .scope = std::string{spec.scope},
         .path = resolved,
         .message = std::string{spec.invalid_file_message}});
  };

  if (req.include_defaults) {
    for (const DiscoverySourceDir& src : req.default_dirs) {
      if (!src.path.empty()) {
        scan_dir(src.path, src.scope);
      }
    }
    for (const std::string& raw : req.settings_paths) {
      load_path_entry(raw, ResourceScope::kExplicit,
                      DiagnosticSeverity::kWarning);
    }
  }
  for (const std::string& raw : req.explicit_paths) {
    load_path_entry(raw, ResourceScope::kExplicit, DiagnosticSeverity::kError);
  }
  for (auto& d : collisions) {
    diagnostics_out.push_back(std::move(d));
  }
}

}  // namespace pike::config::detail
