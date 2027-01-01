#pragma once

// Shared test-runner support for pike_tests and runner fixture executables.
// Include <doctest/doctest.h> (with DOCTEST_CONFIG_IMPLEMENT in the owning TU)
// before this header.

#include <doctest/doctest.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace pike::test {

// Distinct exit status for a test process ended by a failed REQUIRE / FAIL.
inline constexpr int kRequireFailureExitCode = 86;

inline std::string EscapeJournalField(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

inline void WriteFdAll(int fd, std::string_view text) {
  std::size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t n = ::write(fd, text.data() + offset, text.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
}

// Per-process temp root: TMPDIR, HOME, and temp_directory_path() all point
// inside it. Whoever creates the root owns removing it: check.sh passes
// PIKE_TEST_TMPDIR and removes it after each child process exits (destructors
// do not run when a failed REQUIRE ends a process); a directly-run process
// creates its own root and removes it on normal exit.
struct ProcessTempDir {
  std::string root{};
  bool owned_by_process{false};
};

inline ProcessTempDir SetupProcessTempDir() {
  ProcessTempDir out;
  if (const char* given = std::getenv("PIKE_TEST_TMPDIR");
      given != nullptr && *given != '\0') {
    out.root = given;
  } else {
    const char* base_env = std::getenv("TMPDIR");
    const std::string base =
        base_env != nullptr && *base_env != '\0' ? base_env : "/tmp";
    std::string pattern = base + "/pike-test-proc-XXXXXX";
    if (char* made = ::mkdtemp(pattern.data()); made != nullptr) {
      out.root = made;
      out.owned_by_process = true;
    }
  }
  if (!out.root.empty()) {
    ::setenv("TMPDIR", out.root.c_str(), 1);
    const std::string home = out.root + "/home";
    std::error_code ec;
    std::filesystem::create_directories(home, ec);
    ::setenv("HOME", home.c_str(), 1);
  }
  return out;
}

inline void CleanupProcessTempDir(const ProcessTempDir& dir) {
  if (!dir.owned_by_process || dir.root.empty()) return;
  std::error_code ec;
  std::filesystem::remove_all(dir.root, ec);
}

[[noreturn]] inline void ReportRequireAndExit(std::string_view message) {
  WriteFdAll(STDERR_FILENO, message);
  WriteFdAll(STDERR_FILENO, "\n");
  std::fflush(nullptr);
  std::_Exit(kRequireFailureExitCode);
}

// Out-of-test REQUIRE failure (e.g. in a global initializer or main).
inline void HandleOutOfTestAssert(const doctest::AssertData& ad) {
  if (!ad.m_failed) return;
  if ((ad.m_at & doctest::assertType::is_require) == 0) std::abort();
  std::ostringstream oss;
  oss << ad.m_file << ':' << ad.m_line
      << ": FATAL ERROR: REQUIRE failed "
         "outside a test case; ending process\n";
  doctest::fulltext_log_assert_to_stream(oss, ad);
  ReportRequireAndExit(oss.str());
}

// Single listener owning run stats (for check.sh's zero-case/zero-assert
// guard), per-case progress journals (for restart after early process exit and
// for naming every case), and fatal REQUIRE / FAIL handling under
// -fno-exceptions.
class RunnerListener : public doctest::IReporter {
 public:
  explicit RunnerListener(const doctest::ContextOptions&) {
    if (const char* path = std::getenv("PIKE_TEST_JOURNAL_FILE");
        path != nullptr && *path != '\0') {
      journal_fd_ =
          ::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    }
  }

  RunnerListener(const RunnerListener&) = delete;
  RunnerListener& operator=(const RunnerListener&) = delete;

  ~RunnerListener() override {
    if (journal_fd_ >= 0) ::close(journal_fd_);
  }

  void test_run_start() override {
    const auto* opt = doctest::getContextOptions();
    const unsigned first = opt != nullptr ? opt->first : 1U;
    next_index_ = first > 0U ? first : 1U;
  }

  void test_case_start(const doctest::TestCaseData& tc) override {
    ++started_;
    failed_asserts_in_case_ = 0;
    current_index_ = next_index_++;
    current_name_ = tc.m_name != nullptr ? tc.m_name : "";
    WriteJournal("start\t" + std::to_string(current_index_) + "\t" +
                 EscapeJournalField(current_name_) + "\n");
  }

  void test_case_end(const doctest::CurrentTestCaseStats& st) override {
    WriteJournal("end\t" + std::to_string(current_index_) + "\t" +
                 (st.testCaseSuccess ? "1" : "0") + "\t" +
                 std::to_string(st.numAssertsFailedCurrentTest) + "\n");
  }

  void test_case_exception(const doctest::TestCaseException& e) override {
    if (e.is_crash)
      WriteJournal("crash\t" + std::to_string(current_index_) + "\t" +
                   EscapeJournalField(e.error_string.c_str()) + "\n");
  }

  void log_assert(const doctest::AssertData& ad) override {
    if (ad.m_failed && (ad.m_at & doctest::assertType::is_warn) == 0)
      ++failed_asserts_in_case_;
    if (!ad.m_failed || (ad.m_at & doctest::assertType::is_require) == 0 ||
        (ad.m_at & doctest::assertType::is_warn) != 0)
      return;
    std::ostringstream oss;
    oss << ad.m_file << ':' << ad.m_line
        << ": FATAL ERROR: failed REQUIRE; ending test process (case \""
        << current_name_ << "\")\n";
    doctest::fulltext_log_assert_to_stream(oss, ad);
    AppendContexts(oss);
    WriteJournal("require_fail\t" + std::to_string(current_index_) + "\t" +
                 std::to_string(failed_asserts_in_case_) + "\n");
    ReportRequireAndExit(oss.str());
  }

  void log_message(const doctest::MessageData& md) override {
    if ((md.m_severity & doctest::assertType::is_warn) == 0 &&
        (md.m_severity & (doctest::assertType::is_check |
                          doctest::assertType::is_require)) != 0) {
      ++failed_asserts_in_case_;
    }
    if ((md.m_severity & doctest::assertType::is_require) == 0 ||
        (md.m_severity & doctest::assertType::is_warn) != 0)
      return;
    std::ostringstream oss;
    oss << md.m_file << ':' << md.m_line
        << ": FATAL ERROR: failed FAIL; ending test process (case \""
        << current_name_ << "\")\n  message: "
        << (md.m_string.c_str() != nullptr ? md.m_string.c_str() : "") << "\n";
    AppendContexts(oss);
    WriteJournal("require_fail\t" + std::to_string(current_index_) + "\t" +
                 std::to_string(failed_asserts_in_case_) + "\n");
    ReportRequireAndExit(oss.str());
  }

  void test_run_end(const doctest::TestRunStats& stats) override {
    if (const char* path = std::getenv("PIKE_TEST_STATS_FILE");
        path != nullptr) {
      std::FILE* file = std::fopen(path, "a");
      if (file != nullptr) {
        std::fprintf(file, "%u %u %d %d\n", started_, stats.numTestCasesFailed,
                     stats.numAsserts, stats.numAssertsFailed);
        std::fclose(file);
      }
    }
    WriteJournal("run_end\t" + std::to_string(started_) + "\n");
  }

  void report_query(const doctest::QueryData& q) override {
    const char* list_path = std::getenv("PIKE_TEST_CASE_LIST_FILE");
    if (list_path == nullptr || *list_path == '\0') return;
    std::FILE* file = std::fopen(list_path, "w");
    if (file == nullptr) return;
    for (unsigned i = 0; i < q.num_data; ++i) {
      const char* name = q.data[i]->m_name != nullptr ? q.data[i]->m_name : "";
      const std::string line = EscapeJournalField(name) + "\n";
      std::fwrite(line.data(), 1, line.size(), file);
    }
    std::fclose(file);
  }

  void test_case_reenter(const doctest::TestCaseData&) override {}
  void subcase_start(const doctest::SubcaseSignature&) override {}
  void subcase_end() override {}
  void test_case_skipped(const doctest::TestCaseData&) override {}

 private:
  void AppendContexts(std::ostringstream& oss) {
    const int n = get_num_active_contexts();
    const auto* const* contexts = get_active_contexts();
    for (int i = 0; i < n; ++i) {
      if (contexts[i] == nullptr) continue;
      std::ostringstream line;
      contexts[i]->stringify(&line);
      if (!line.str().empty()) oss << "  context: " << line.str() << '\n';
    }
  }

  void WriteJournal(const std::string& line) {
    if (journal_fd_ < 0) return;
    WriteFdAll(journal_fd_, line);
  }

  unsigned started_{0};
  unsigned next_index_{1};
  unsigned current_index_{0};
  int failed_asserts_in_case_{0};
  std::string current_name_{};
  int journal_fd_{-1};
};

DOCTEST_REGISTER_LISTENER("pike-run-stats", 1, RunnerListener);

}  // namespace pike::test
