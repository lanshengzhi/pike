import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import audit_worker_syscalls as audit


class ParseAllowlistTest(unittest.TestCase):
    def test_extracts_nr_names_and_ignores_rest(self) -> None:
        source = """
        __NR_read, __NR_write,
        __NR_fcntl,
        int unrelated = 3;
        """
        self.assertEqual(audit.parse_allowlist(source), {"read", "write", "fcntl"})

    def test_real_source_contains_core_syscalls(self) -> None:
        root = pathlib.Path(__file__).resolve().parent.parent
        allowed = audit.parse_allowlist(
            (root / "src" / "tools" / "CodemodeWorker.cpp").read_text(encoding="utf-8")
        )
        for name in ("read", "write", "mmap", "munmap", "futex", "exit_group"):
            self.assertIn(name, allowed)
        for name in ("openat", "socket", "execve", "clone", "connect", "prlimit64"):
            self.assertNotIn(name, allowed)


class ParseTraceTest(unittest.TestCase):
    TRACE = """\
1000 execve("/bin/pike", ["pike"], 0x0) = 0
1000 mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, 3, 0) = 0x1
1000 prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) = 0
1000 setrlimit(RLIMIT_CORE, {rlim_cur=0, rlim_max=0}) = 0
1000 read(0, "{\\"type\\":\\"start\\"}", 4096) = 17
1000 getrandom("\\x00", 8, GRND_NONBLOCK) = 8
1000 openat(AT_FDCWD, "/etc/passwd", O_RDONLY) = -1 EPERM
1000 +++ exited with 0 +++
"""

    def test_after_filter_only_collects_post_marker_calls(self) -> None:
        seen = audit.parse_trace(self.TRACE, after_filter=True)
        self.assertEqual(seen, {1000: {"read", "getrandom", "openat"}})

    def test_without_filter_collects_everything(self) -> None:
        seen = audit.parse_trace(self.TRACE, after_filter=False)
        self.assertEqual(
            seen[1000],
            {"execve", "mmap", "prctl", "setrlimit", "read", "getrandom", "openat"},
        )

    def test_multi_pid_trace_is_split(self) -> None:
        trace = (
            "11 mmap(NULL, 1, 0, 0, 0, 0) = 0x1\n"
            "11 read(0, \"a\", 1) = 1\n"
            "11 write(1, \"a\", 1) = 1\n"
            "12 mmap(NULL, 1, 0, 0, 0, 0) = 0x1\n"
            "12 read(0, \"b\", 1) = 1\n"
            "12 write(1, \"b\", 1) = 1\n"
        )
        seen = audit.parse_trace(trace, after_filter=True)
        self.assertEqual(seen, {11: {"read", "write"}, 12: {"read", "write"}})


class ScenarioTest(unittest.TestCase):
    def test_start_frame_shape(self) -> None:
        frame = audit.start_frame("return 1;")
        self.assertEqual(frame["type"], "start")
        self.assertEqual(frame["code"], "return 1;")
        names = {tool["raw_name"] for tool in frame["callable_tools"]}
        self.assertIn("mcp__acme__get", names)

    def test_tool_call_and_discover_replies_use_id(self) -> None:
        self.assertEqual(
            audit.respond({"type": "tool_call", "call_id": 7}),
            {"type": "tool_result", "id": 7, "ok": True, "is_json": False, "value": "ok"},
        )
        reply = audit.respond({"type": "discover", "request_id": 3, "action": "api"})
        self.assertEqual(reply["id"], 3)
        self.assertEqual(reply["value"], "[]")
        self.assertIsNone(audit.respond({"type": "output"}))


if __name__ == "__main__":
    unittest.main()
