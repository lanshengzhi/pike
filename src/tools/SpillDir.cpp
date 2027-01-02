#include "SpillDir.hpp"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace pike::tools::spill {
namespace {

namespace fs = std::filesystem;

std::string SanitizeSegment(std::string_view raw, std::string_view fallback) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    const auto uc = static_cast<unsigned char>(ch);
    out.push_back((std::isalnum(uc) != 0 || ch == '-' || ch == '_' || ch == '.')
                      ? ch
                      : '_');
  }
  return (out.empty() || out == "." || out == "..") ? std::string{fallback}
                                                    : out;
}

std::string ResolveNormalizedArtifactsDir(std::string_view artifacts_dir,
                                          std::string_view workspace_root) {
  if (artifacts_dir.empty()) {
    return {};
  }
  fs::path base{artifacts_dir};
  if (base.is_relative() && !workspace_root.empty()) {
    base = fs::path{workspace_root} / base;
  }
  if (base.is_relative()) {
    std::error_code ec;
    if (const fs::path abs = fs::absolute(base, ec); !ec && !abs.empty()) {
      base = abs;
    }
  }
  return base.lexically_normal().generic_string();
}

}  // namespace

std::string ResolveSessionSpillSubdir(std::string_view artifacts_dir,
                                      std::string_view workspace_root,
                                      std::string_view session_id) {
  const std::string artifacts_root =
      ResolveNormalizedArtifactsDir(artifacts_dir, workspace_root);
  if (artifacts_root.empty()) return {};
  return (fs::path{artifacts_root} / SanitizeSegment(session_id, "default"))
      .generic_string();
}

std::string ResolveSessionSpillDir(std::string_view artifacts_dir,
                                   std::string_view workspace_root,
                                   std::string_view session_id,
                                   std::string_view fallback_prefix,
                                   std::string& fallback_spill_dir) {
  const std::string subdir =
      ResolveSessionSpillSubdir(artifacts_dir, workspace_root, session_id);
  if (!subdir.empty()) return subdir;
  if (!fallback_spill_dir.empty()) return fallback_spill_dir;

  std::error_code ec;
  fs::path tmp_base = fs::temp_directory_path(ec);
  if (ec || tmp_base.empty()) tmp_base = "/tmp";
  std::string tmpl =
      (tmp_base / (std::string{fallback_prefix} + "-XXXXXX")).generic_string();
  if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
    fallback_spill_dir = made;
    return fallback_spill_dir;
  }
  return {};
}

}  // namespace pike::tools::spill
