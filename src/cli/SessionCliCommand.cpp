#include "pike/cli/SessionCliCommand.hpp"

#include "CliUtils.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace pike::cli {
namespace {

std::string OneLinePreview(std::string_view text, std::size_t max_chars) {
  std::string out;
  out.reserve(text.size() < max_chars ? text.size() : max_chars);
  bool prev_space = false;
  for (const char ch : text) {
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
      if (!prev_space && !out.empty()) {
        out.push_back(' ');
        prev_space = true;
      }
      continue;
    }
    prev_space = false;
    out.push_back(ch);
    if (out.size() >= max_chars) {
      out += "...";
      break;
    }
  }
  return out;
}

int EmitErrorCode(const pike::Error& err) {
  detail::EmitErr(pike::FormatError(err));
  return 1;
}

}  // namespace

std::string FormatSessionCliHelp() {
  return "Usage:\n"
         "  pike session list [--all] [--session-dir <dir>]\n"
         "  pike session search <query> [--all] [--limit <n>] [--session-dir "
         "<dir>]\n"
         "  pike session export <id|path> [out.jsonl] [--session-dir <dir>]\n"
         "  pike session import <in.jsonl> [--session-dir <dir>]\n"
         "  pike session delete <id|locator> [--session-dir <dir>]\n";
}

int RunSessionCliCommand(const SessionCliPlan& plan) {
  switch (plan.subcommand) {
    case SessionSubcommand::kList: {
      auto listed =
          plan.all_workspaces
              ? pike::session::ListAllPersistedSessions(plan.session_dir)
              : pike::session::ListPersistedSessions(plan.session_dir,
                                                     plan.cwd);
      if (!listed.has_value()) {
        return EmitErrorCode(listed.error());
      }
      if (listed->empty()) {
        detail::EmitOut("No persisted sessions found.");
        return 0;
      }
      std::fprintf(stdout, "%-24s %-6s %-28s %s\n", "SESSION_ID", "MSGS",
                   "WORKSPACE", "TITLE");
      for (const pike::session::SessionSummary& s : *listed) {
        const std::string workspace = OneLinePreview(s.cwd, 28);
        const std::string title =
            OneLinePreview(s.title.empty() ? "(untitled)" : s.title, 64);
        std::fprintf(stdout, "%-24s %-6zu %-28s %s\n", s.session_id.c_str(),
                     s.message_count, workspace.c_str(), title.c_str());
      }
      return 0;
    }
    case SessionSubcommand::kSearch: {
      auto hits = pike::session::SearchPersistedSessions(
          plan.target, plan.all_workspaces, plan.limit, plan.cwd,
          plan.session_dir);
      if (!hits.has_value()) {
        return EmitErrorCode(hits.error());
      }
      if (hits->empty()) {
        detail::EmitOut("No matching session records found.");
        return 0;
      }
      for (const pike::session::SessionSearchHit& hit : *hits) {
        const std::string snippet = OneLinePreview(hit.snippet, 96);
        const std::string title =
            OneLinePreview(hit.title.empty() ? "(untitled)" : hit.title, 40);
        std::fprintf(stdout, "%s  [%s]  %s\n  %s\n", hit.session_id.c_str(),
                     hit.kind.c_str(), title.c_str(), snippet.c_str());
      }
      return 0;
    }
    case SessionSubcommand::kExport: {
      auto exported = pike::session::ExportSessionToJsonl(
          plan.target, plan.output_path, plan.cwd, plan.session_dir);
      if (!exported.has_value()) {
        return EmitErrorCode(exported.error());
      }
      detail::EmitOut("Exported to: " + *exported);
      return 0;
    }
    case SessionSubcommand::kImport: {
      auto imported = pike::session::ImportSessionFromJsonl(
          plan.target, plan.cwd, plan.session_dir);
      if (!imported.has_value()) {
        return EmitErrorCode(imported.error());
      }
      detail::EmitOut("Imported session: " + *imported);
      return 0;
    }
    case SessionSubcommand::kDelete: {
      auto deleted =
          pike::session::DeletePersistedSession(plan.target, plan.session_dir);
      if (!deleted.has_value()) {
        return EmitErrorCode(deleted.error());
      }
      detail::EmitOut("Deleted session: " + plan.target);
      return 0;
    }
  }
  return 0;
}

}  // namespace pike::cli
