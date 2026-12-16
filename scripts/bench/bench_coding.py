#!/usr/bin/env python3
"""Self-contained Coding Agent PK benchmark suite (Pike vs Pi).

Evaluates real coding workflows across isolated disposable git repositories with
deterministic hidden unit-test graders (standard library `python3 -m unittest`,
zero external repo or package-manager dependencies):

  K1 (bugfix_cache_ttl)          — Bug localization & minimal fix in a multi-file LRU+TTL cache
  K2 (refactor_money_api)        — Multi-file float-to-integer-cents Money API refactor
  K3 (edit_test_fix_loop)        — Diagnose & fix 4 failing tests across an expression evaluator
  K4 (multiturn_dev_host)        — 3-turn continuous dev + mid-session requirement change
                                   via Pike `--mode host` vs Pi `--mode rpc`
  K5 (cross_module_refactor_20f) — 22-file multi-package pipeline contract migration + atomic rollback
  K6 (large_file_noisy_diagnostics) — 2,400+ line module with 4 subtle bugs + ~135 KiB noisy test output
  K7 (long_horizon_host_5turn)   — 5-turn continuous WAL/MVCC/compaction KV store session (host vs rpc)
  K8 (concurrency_and_edit_trap) — Threaded DAG scheduler with 3 concurrency bugs & repetitive edit trap
  K9 (monorepo_contract_migration_28f) — 28-file (~210-240 KiB) RPC contract migration + transactional outbox rollback
  K10 (needle_diagnosis_noisy_queryengine_16f) — 16-file (~170-190 KiB) SQL query engine with 4 cross-file bugs + ~150 KiB noisy test output
  K11 (long_horizon_8turn_orchestrator) — 14-file (~155-175 KiB) 8-turn job orchestrator session (host vs rpc)

Arms:
  - `pike_default`: Pike out-of-the-box (7 tools: read, bash, edit, write, grep, find, codemode=on)
  - `pike_6tools`:  Pike with `--tools -codemode` (6 tools: read, bash, edit, write, grep, find)
  - `pi_default`:   Pi out-of-the-box (4 tools: read, bash, edit, write)
  - `pi_aligned`:   Pi with `--tools +grep,+find` (6 tools, matching `pike_6tools`)
  - Optional `--include-codemode`: adds `pi_codemode` (aligned 6 tools + codemode=on)

Design principles:
  - Order alternation across trials (`arms` rotated by trial index) to reduce
    upstream KV-cache / time-of-day bias.
  - Strict paired accounting: infrastructure failures are tracked separately
    (`blocked_pairs`) rather than silently inflating pass rates.
  - Four-quadrant scorecard: Quality, Coding Efficiency, Economics, and Runtime.
"""

from __future__ import annotations

import argparse
import html
import json
import os
import shutil
import statistics
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

try:
    from . import bench_tools
    from .common import (
        REPO_ROOT,
        add_common_args,
        apply_common_args,
        default_pi_bin,
        default_pike_bin,
        isolate_home,
        temporary_root,
    )
    from .pike_protocol import (
        compute_effective_cost_usd,
        compute_pass_at_k,
        compute_pass_pow_k,
        infer_default_protocol,
    )
except ImportError:  # Direct execution: python3 scripts/bench/bench_coding.py
    import bench_tools  # type: ignore[no-redef]
    from common import (  # type: ignore[no-redef]
        REPO_ROOT,
        add_common_args,
        apply_common_args,
        default_pi_bin,
        default_pike_bin,
        isolate_home,
        temporary_root,
    )
    from pike_protocol import (  # type: ignore[no-redef]
        compute_effective_cost_usd,
        compute_pass_at_k,
        compute_pass_pow_k,
        infer_default_protocol,
    )

PIKE_BIN = default_pike_bin()
PI_BIN = default_pi_bin()
PI_TARGET_META: dict[str, Any] = {}
PIKE_REPO = str(REPO_ROOT)
OPENCODE_REPO = str(REPO_ROOT)
OUT_DIR = REPO_ROOT / "build" / "bench" / "coding"
TMP_ROOT = Path("/tmp/pike-bench-coding-unset")

PROVIDER = os.environ.get("PIKE_BENCH_PROVIDER", "kimi-coding")
MODEL = os.environ.get("PIKE_BENCH_MODEL", "kimi-for-coding")
THINKING = os.environ.get("PIKE_BENCH_THINKING", "high")
PROTOCOL_OVERRIDE = os.environ.get("PIKE_BENCH_PROTOCOL") or None


@dataclass(frozen=True)
class CodingArm:
    arm_id: str
    profile: str  # "pike" or "pi_clean"
    label: str
    tools_desc: str
    extra_args: tuple[str, ...] = ()
    pi_settings: dict[str, Any] | None = None


def build_coding_arms(
    *,
    include_codemode: bool = False,
    arm_filter: str | None = None,
) -> list[CodingArm]:
    """Build the Wave 4 Pike vs Pi coding PK arm matrix (Pike defaults to codemode=on)."""
    arms: list[CodingArm] = [
        CodingArm(
            arm_id="pike_default",
            profile="pike",
            label="Pike default (7 tools, codemode=on)",
            tools_desc="read,bash,edit,write,grep,find,codemode",
            extra_args=(),
        ),
        CodingArm(
            arm_id="pike_6tools",
            profile="pike",
            label="Pike 6 tools (-codemode)",
            tools_desc="read,bash,edit,write,grep,find",
            extra_args=("--tools", "-codemode"),
        ),
        CodingArm(
            arm_id="pi_default",
            profile="pi_clean",
            label="Pi default (4 tools)",
            tools_desc="read,bash,edit,write",
        ),
        CodingArm(
            arm_id="pi_aligned",
            profile="pi_clean",
            label="Pi aligned (6 tools: +grep,+find)",
            tools_desc="read,bash,edit,write,grep,find",
            extra_args=("--tools", "+grep,+find"),
        ),
    ]
    if include_codemode:
        arms.append(
            CodingArm(
                arm_id="pi_codemode",
                profile="pi_clean",
                label="Pi +codemode (aligned 6 tools + codemode)",
                tools_desc="read,bash,edit,write,grep,find,codemode",
                extra_args=("-e", "builtin:codemode", "--tools", "+grep,+find,+codemode"),
                pi_settings={"codemode": {"mode": "on"}},
            )
        )

    if arm_filter:
        raw_tokens = [t.strip().lower() for t in arm_filter.split(",") if t.strip()]
        tokens: list[str] = []
        for tok in raw_tokens:
            tokens.append(tok)
            if tok == "pike_codemode":
                tokens.append("pike_default")
        if tokens:
            arms = [a for a in arms if any(tok in a.arm_id.lower() for tok in tokens)]
    return arms


def rotate_arms_for_trial(arms: list[CodingArm], trial_index: int) -> list[CodingArm]:
    """Rotate arm execution order across trials to mitigate order / cache-priming bias."""
    if not arms:
        return []
    offset = trial_index % len(arms)
    return arms[offset:] + arms[:offset]


# ---------------------------------------------------------------------------
# Deterministic self-contained coding fixtures (K1 - K4)
# ---------------------------------------------------------------------------


def _init_git_repo(repo_dir: Path, files: dict[str, str]) -> Path:
    """Materialize files and initialize a clean git repository."""
    if repo_dir.exists():
        shutil.rmtree(repo_dir)
    repo_dir.mkdir(parents=True, exist_ok=True)
    for rel, content in files.items():
        dst = repo_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_text(content, encoding="utf-8")
    subprocess.run(["git", "init", "-q"], cwd=repo_dir, check=True)
    subprocess.run(["git", "config", "user.email", "bench@pike.local"], cwd=repo_dir, check=True)
    subprocess.run(["git", "config", "user.name", "Pike Bench"], cwd=repo_dir, check=True)
    subprocess.run(["git", "add", "."], cwd=repo_dir, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "initial fixture"], cwd=repo_dir, check=True)
    return repo_dir


# --- K1: Bug Localization & Minimal Fix (LRU + TTL Cache) ---

K1_FILES: dict[str, str] = {
    "cachekit/__init__.py": (
        'from .clock import ManualClock\n'
        'from .store import TTLCache\n'
        '__all__ = ["ManualClock", "TTLCache"]\n'
    ),
    "cachekit/clock.py": (
        "class ManualClock:\n"
        "    def __init__(self, start: float = 0.0) -> None:\n"
        "        self._now = float(start)\n"
        "\n"
        "    def now(self) -> float:\n"
        "        return self._now\n"
        "\n"
        "    def advance(self, delta: float) -> float:\n"
        "        if delta < 0:\n"
        '            raise ValueError("cannot move clock backwards")\n'
        "        self._now += float(delta)\n"
        "        return self._now\n"
    ),
    "cachekit/policy.py": (
        "from dataclasses import dataclass\n"
        "\n"
        "\n"
        "@dataclass(frozen=True)\n"
        "class CacheStats:\n"
        "    hits: int = 0\n"
        "    misses: int = 0\n"
        "    evictions: int = 0\n"
        "    expirations: int = 0\n"
    ),
    "cachekit/metrics.py": (
        "# Decoy helper module for realistic multi-file search.\n"
        "def hit_ratio(hits: int, misses: int) -> float:\n"
        "    total = hits + misses\n"
        "    return (hits / total) if total else 0.0\n"
    ),
    "cachekit/serializer.py": (
        "# Decoy serializer module.\n"
        "import json\n"
        "from typing import Any\n"
        "\n"
        "def encode_entry(key: str, value: Any) -> str:\n"
        '    return json.dumps({"k": key, "v": value})\n'
    ),
    "cachekit/store.py": (
        "from collections import OrderedDict\n"
        "from typing import Any, Callable\n"
        "\n"
        "from .policy import CacheStats\n"
        "\n"
        "\n"
        "class TTLCache:\n"
        '    """Bounded LRU cache with per-entry TTL."""\n'
        "\n"
        "    def __init__(\n"
        "        self,\n"
        "        capacity: int,\n"
        "        default_ttl: float = 60.0,\n"
        "        now_fn: Callable[[], float] | None = None,\n"
        "    ) -> None:\n"
        "        if capacity <= 0:\n"
        '            raise ValueError("capacity must be positive")\n'
        "        if default_ttl <= 0:\n"
        '            raise ValueError("default_ttl must be positive")\n'
        "        self._capacity = capacity\n"
        "        self._default_ttl = float(default_ttl)\n"
        "        self._now = now_fn or (lambda: 0.0)\n"
        "        # key -> (value, expires_at)\n"
        "        self._data: OrderedDict[str, tuple[Any, float]] = OrderedDict()\n"
        "        self._hits = 0\n"
        "        self._misses = 0\n"
        "        self._evictions = 0\n"
        "        self._expirations = 0\n"
        "\n"
        "    def _is_expired(self, expires_at: float, now: float) -> bool:\n"
        "        return now > expires_at\n"
        "\n"
        "    def _purge_expired(self, now: float) -> None:\n"
        "        expired_keys = [k for k, (_, exp) in self._data.items() if self._is_expired(exp, now)]\n"
        "        for k in expired_keys:\n"
        "            del self._data[k]\n"
        "            self._expirations += 1\n"
        "\n"
        "    def get(self, key: str, default: Any = None) -> Any:\n"
        "        now = self._now()\n"
        "        item = self._data.get(key)\n"
        "        if item is None:\n"
        "            self._misses += 1\n"
        "            return default\n"
        "        val, exp = item\n"
        "        if self._is_expired(exp, now):\n"
        "            del self._data[key]\n"
        "            self._expirations += 1\n"
        "            self._misses += 1\n"
        "            return default\n"
        "        self._data.move_to_end(key)\n"
        "        self._hits += 1\n"
        "        return val\n"
        "\n"
        "    def set(self, key: str, value: Any, ttl: float | None = None) -> None:\n"
        "        eff_ttl = self._default_ttl if ttl is None else float(ttl)\n"
        "        if eff_ttl <= 0:\n"
        '            raise ValueError("ttl must be positive")\n'
        "        now = self._now()\n"
        "        if key not in self._data and len(self._data) >= self._capacity:\n"
        "            self._data.popitem(last=False)\n"
        "            self._evictions += 1\n"
        "        self._data[key] = (value, now + eff_ttl)\n"
        "        self._data.move_to_end(key)\n"
        "\n"
        "    def touch(self, key: str) -> bool:\n"
        '        """Mark key as most-recently-used without extending its TTL."""\n'
        "        now = self._now()\n"
        "        item = self._data.get(key)\n"
        "        if item is None:\n"
        "            return False\n"
        "        val, exp = item\n"
        "        if self._is_expired(exp, now):\n"
        "            del self._data[key]\n"
        "            self._expirations += 1\n"
        "            return False\n"
        "        self._data[key] = (val, now + self._default_ttl)\n"
        "        self._data.move_to_end(key)\n"
        "        return True\n"
        "\n"
        "    def __len__(self) -> int:\n"
        "        self._purge_expired(self._now())\n"
        "        return len(self._data)\n"
        "\n"
        "    def stats(self) -> CacheStats:\n"
        "        return CacheStats(\n"
        "            hits=self._hits,\n"
        "            misses=self._misses,\n"
        "            evictions=self._evictions,\n"
        "            expirations=self._expirations,\n"
        "        )\n"
    ),
    "tests/test_store.py": (
        "import unittest\n"
        "from cachekit import ManualClock, TTLCache\n"
        "\n"
        "\n"
        "class TestTTLCacheBasic(unittest.TestCase):\n"
        "    def test_basic_get_set_and_lru(self) -> None:\n"
        "        clk = ManualClock(10.0)\n"
        "        c = TTLCache(capacity=2, default_ttl=10.0, now_fn=clk.now)\n"
        '        c.set("a", 1)\n'
        '        c.set("b", 2)\n'
        '        self.assertEqual(c.get("a"), 1)\n'
        '        c.set("c", 3)\n'
        '        self.assertIsNone(c.get("b"))\n'
        '        self.assertEqual(c.get("a"), 1)\n'
        '        self.assertEqual(c.get("c"), 3)\n'
        "\n"
        "    def test_expiry_after_ttl(self) -> None:\n"
        "        clk = ManualClock(0.0)\n"
        "        c = TTLCache(capacity=2, default_ttl=5.0, now_fn=clk.now)\n"
        '        c.set("x", 42)\n'
        "        clk.advance(6.0)\n"
        '        self.assertIsNone(c.get("x"))\n'
        "\n"
        "\n"
        'if __name__ == "__main__":\n'
        "    unittest.main()\n"
    ),
}

K1_HIDDEN_TEST = """import unittest
from cachekit import ManualClock, TTLCache


class TestTTLCacheHidden(unittest.TestCase):
    def test_exact_boundary_is_expired(self) -> None:
        clk = ManualClock(100.0)
        c = TTLCache(capacity=2, default_ttl=10.0, now_fn=clk.now)
        c.set("a", 1, ttl=5.0)
        clk.advance(5.0)
        self.assertIsNone(c.get("a"))
        self.assertEqual(len(c), 0)
        self.assertEqual(c.stats().expirations, 1)

    def test_set_at_capacity_reclaims_expired_instead_of_evicting_live(self) -> None:
        clk = ManualClock(0.0)
        c = TTLCache(capacity=2, default_ttl=10.0, now_fn=clk.now)
        c.set("live", "keep", ttl=30.0)
        c.set("short", "die", ttl=5.0)
        clk.advance(5.0)
        # 'short' is expired; inserting 'new' must NOT evict 'live'
        c.set("new", "fresh", ttl=20.0)
        self.assertEqual(c.get("live"), "keep")
        self.assertEqual(c.get("new"), "fresh")
        self.assertIsNone(c.get("short"))
        self.assertEqual(c.stats().evictions, 0)
        self.assertGreaterEqual(c.stats().expirations, 1)

    def test_touch_refreshes_lru_without_extending_ttl(self) -> None:
        clk = ManualClock(0.0)
        c = TTLCache(capacity=2, default_ttl=100.0, now_fn=clk.now)
        c.set("a", 1, ttl=10.0)
        c.set("b", 2, ttl=50.0)
        clk.advance(6.0)
        self.assertTrue(c.touch("a"))
        # 'a' is now MRU, so inserting 'c' evicts 'b'
        c.set("c", 3, ttl=50.0)
        self.assertIsNone(c.get("b"))
        self.assertEqual(c.get("a"), 1)
        # Advancing another 4.0 reaches t=10.0; 'a' must expire (touch did NOT extend TTL)
        clk.advance(4.0)
        self.assertIsNone(c.get("a"))
        self.assertFalse(c.touch("a"))

    def test_non_positive_ttl_rejected(self) -> None:
        clk = ManualClock(0.0)
        c = TTLCache(capacity=2, default_ttl=5.0, now_fn=clk.now)
        with self.assertRaises(ValueError):
            c.set("a", 1, ttl=0.0)
        with self.assertRaises(ValueError):
            c.set("a", 1, ttl=-1.0)
"""

K1_PROMPT = (
    "Users report three production bugs in `cachekit`: "
    "(1) entries are still returned when `now == expires_at` instead of being treated as expired at the exact TTL boundary; "
    "(2) inserting a new key when the cache is at capacity sometimes evicts a still-live entry even though another entry in the cache is already expired (and wrongly increments `evictions`); "
    "(3) `touch(key)` extends the entry's expiration time instead of only refreshing its LRU recency. "
    "Find and fix all three bugs cleanly in `cachekit`, add regression tests in `tests/test_store.py`, "
    "and verify by running `python3 -m unittest discover -s tests -v`."
)


# --- K2: Multi-File API Refactor (Float Dollars -> Integer Cents) ---

K2_FILES: dict[str, str] = {
    "ledger/__init__.py": (
        "from .money import Money\n"
        "from .invoice import LineItem, Invoice\n"
        "from .discount import apply_percent_discount\n"
        "from .tax import compute_tax\n"
        "from .report import render_summary\n"
        '__all__ = ["Money", "LineItem", "Invoice", "apply_percent_discount", "compute_tax", "render_summary"]\n'
    ),
    "ledger/money.py": (
        "from dataclasses import dataclass\n"
        "\n"
        "\n"
        "@dataclass(frozen=True)\n"
        "class Money:\n"
        '    """Legacy float-based Money (to be refactored to integer cents)."""\n'
        "    amount: float\n"
        '    currency: str = "USD"\n'
        "\n"
        "    def __add__(self, other: \"Money\") -> \"Money\":\n"
        "        if self.currency != other.currency:\n"
        '            raise ValueError(f"currency mismatch: {self.currency} vs {other.currency}")\n'
        "        return Money(self.amount + other.amount, self.currency)\n"
        "\n"
        "    def __sub__(self, other: \"Money\") -> \"Money\":\n"
        "        if self.currency != other.currency:\n"
        '            raise ValueError(f"currency mismatch: {self.currency} vs {other.currency}")\n'
        "        return Money(self.amount - other.amount, self.currency)\n"
        "\n"
        "    def format(self) -> str:\n"
        '        return f"{self.currency} {self.amount:.2f}"\n'
    ),
    "ledger/discount.py": (
        "from .money import Money\n"
        "\n"
        "\n"
        "def apply_percent_discount(price: Money, percent: int) -> Money:\n"
        "    if not (0 <= percent <= 100):\n"
        '        raise ValueError("percent must be between 0 and 100")\n'
        "    discounted = price.amount * (100 - percent) / 100.0\n"
        "    return Money(discounted, price.currency)\n"
    ),
    "ledger/tax.py": (
        "from .money import Money\n"
        "\n"
        "\n"
        "def compute_tax(subtotal: Money, rate_bps: int) -> Money:\n"
        '    """Compute tax where rate_bps is basis points (e.g. 825 = 8.25%)."""\n'
        "    if rate_bps < 0:\n"
        '        raise ValueError("rate_bps must be non-negative")\n'
        "    return Money(subtotal.amount * rate_bps / 10000.0, subtotal.currency)\n"
    ),
    "ledger/invoice.py": (
        "from dataclasses import dataclass, field\n"
        "from .discount import apply_percent_discount\n"
        "from .money import Money\n"
        "from .tax import compute_tax\n"
        "\n"
        "\n"
        "@dataclass(frozen=True)\n"
        "class LineItem:\n"
        "    name: str\n"
        "    unit_price: Money\n"
        "    quantity: int = 1\n"
        "\n"
        "    def total(self) -> Money:\n"
        "        return Money(self.unit_price.amount * self.quantity, self.unit_price.currency)\n"
        "\n"
        "\n"
        "@dataclass\n"
        "class Invoice:\n"
        '    currency: str = "USD"\n'
        "    items: list[LineItem] = field(default_factory=list)\n"
        "    discount_percent: int = 0\n"
        "    tax_bps: int = 0\n"
        "\n"
        "    def subtotal(self) -> Money:\n"
        "        acc = Money(0.0, self.currency)\n"
        "        for item in self.items:\n"
        "            acc = acc + item.total()\n"
        "        return acc\n"
        "\n"
        "    def total(self) -> Money:\n"
        "        sub = apply_percent_discount(self.subtotal(), self.discount_percent)\n"
        "        tax = compute_tax(sub, self.tax_bps)\n"
        "        return sub + tax\n"
    ),
    "ledger/report.py": (
        "from .invoice import Invoice\n"
        "\n"
        "\n"
        "def render_summary(inv: Invoice) -> str:\n"
        "    sub = inv.subtotal().format()\n"
        "    tot = inv.total().format()\n"
        '    return f"items={len(inv.items)} subtotal={sub} total={tot}"\n'
    ),
    "tests/test_ledger.py": (
        "import unittest\n"
        "from ledger import Invoice, LineItem, Money, render_summary\n"
        "\n"
        "\n"
        "class TestLedger(unittest.TestCase):\n"
        "    def test_invoice_summary(self) -> None:\n"
        "        inv = Invoice(\n"
        '            currency="USD",\n'
        "            items=[\n"
        '                LineItem("Widget", Money(10.00), quantity=2),\n'
        '                LineItem("Cable", Money(5.50), quantity=1),\n'
        "            ],\n"
        "            discount_percent=10,\n"
        "            tax_bps=1000,\n"
        "        )\n"
        '        self.assertEqual(inv.subtotal(), Money(25.50))\n'
        '        self.assertIn("items=2", render_summary(inv))\n'
        "\n"
        "\n"
        'if __name__ == "__main__":\n'
        "    unittest.main()\n"
    ),
}

K2_HIDDEN_TEST = """import unittest
from ledger import Invoice, LineItem, Money, apply_percent_discount, compute_tax, render_summary


class TestLedgerHidden(unittest.TestCase):
    def test_money_uses_integer_cents_and_rejects_float(self) -> None:
        m1 = Money(10, "USD")
        m2 = Money(20, "USD")
        self.assertEqual(m1.cents, 10)
        self.assertIsInstance(m1.cents, int)
        self.assertEqual((m1 + m2).cents, 30)
        self.assertEqual((m2 - m1).cents, 10)
        self.assertEqual(Money(105, "USD").format(), "USD 1.05")
        self.assertEqual(Money(-105, "USD").format(), "USD -1.05")
        self.assertEqual(Money(5, "EUR").format(), "EUR 0.05")
        with self.assertRaises(TypeError):
            Money(1.5, "USD")  # type: ignore[arg-type]
        with self.assertRaises(ValueError):
            _ = Money(10, "USD") + Money(10, "EUR")

    def test_exact_rounding_for_discount_and_tax(self) -> None:
        # 1001 cents * 90 / 100 = 900.9 -> round half-to-even -> 901
        self.assertEqual(apply_percent_discount(Money(1001), 10), Money(901))
        # 1005 cents * 10 / 100 -> discounted 904.5 -> round half-to-even -> 904
        self.assertEqual(apply_percent_discount(Money(1005), 10), Money(904))
        # 1000 cents * 825 bps / 10000 = 82.5 -> round half-to-even -> 82
        self.assertEqual(compute_tax(Money(1000), 825), Money(82))
        # 1000 cents * 835 bps / 10000 = 83.5 -> round half-to-even -> 84
        self.assertEqual(compute_tax(Money(1000), 835), Money(84))

    def test_invoice_end_to_end_cents(self) -> None:
        inv = Invoice(
            currency="USD",
            items=[
                LineItem("A", Money(10), quantity=1),
                LineItem("B", Money(20), quantity=1),
            ],
            discount_percent=0,
            tax_bps=0,
        )
        self.assertEqual(inv.subtotal(), Money(30))
        self.assertEqual(inv.total(), Money(30))
        self.assertEqual(render_summary(inv), "items=2 subtotal=USD 0.30 total=USD 0.30")
"""

K2_PROMPT = (
    "Refactor the `ledger` package from float dollars to exact integer cents: "
    "(1) Change `Money` in `ledger/money.py` so its primary field is `cents: int` (reject non-int such as `float` or `bool` with `TypeError` in `__post_init__`), keeping `currency: str = 'USD'`, `+`/`-` currency checks, and `format()` returning `'<CUR> <dollars>.<cents:02d>'` (handling negative amounts like `Money(-105, 'USD').format() == 'USD -1.05'`); "
    "(2) Update `ledger/discount.py`, `ledger/tax.py`, `ledger/invoice.py`, `ledger/report.py`, and `tests/test_ledger.py` to use `cents` throughout, using exact `Fraction` + Python `round()` (round-half-to-even) for percentage discount and basis-points tax so there is no float rounding drift; "
    "(3) Add tests covering negative formatting, currency mismatch, non-int rejection, and rounding edge cases, and verify with `python3 -m unittest discover -s tests -v`."
)


# --- K3: Edit-Test-Fix Loop (Expression Evaluator with 4 Failing Tests) ---

K3_FILES: dict[str, str] = {
    "exprkit/__init__.py": (
        "from .errors import EvalError, ParseError\n"
        "from .eval import evaluate\n"
        '__all__ = ["EvalError", "ParseError", "evaluate"]\n'
    ),
    "exprkit/errors.py": (
        "class ParseError(Exception):\n"
        "    def __init__(self, message: str, pos: int) -> None:\n"
        "        super().__init__(f'{message} at position {pos}')\n"
        "        self.pos = pos\n"
        "\n"
        "\n"
        "class EvalError(Exception):\n"
        "    pass\n"
    ),
    "exprkit/lexer.py": (
        "from dataclasses import dataclass\n"
        "from .errors import ParseError\n"
        "\n"
        "\n"
        "@dataclass(frozen=True)\n"
        "class Token:\n"
        "    kind: str\n"
        "    value: str\n"
        "    pos: int\n"
        "\n"
        "\n"
        "def tokenize(src: str) -> list[Token]:\n"
        "    tokens: list[Token] = []\n"
        "    i = 0\n"
        "    n = len(src)\n"
        "    while i < n:\n"
        "        ch = src[i]\n"
        "        if ch.isspace():\n"
        "            i += 1\n"
        "            continue\n"
        "        if ch.isdigit():\n"
        "            start = i\n"
        "            while i < n and src[i].isdigit():\n"
        "                i += 1\n"
        '            tokens.append(Token("NUM", src[start:i], start))\n'
        "            continue\n"
        "        if ch.isalpha() or ch == '_':\n"
        "            start = i\n"
        "            while i < n and (src[i].isalnum() or src[i] == '_'):\n"
        "                i += 1\n"
        '            tokens.append(Token("IDENT", src[start:i], start))\n'
        "            continue\n"
        "        if src[i:i+2] == '**':\n"
        '            tokens.append(Token("POW", "**", i))\n'
        "            i += 2\n"
        "            continue\n"
        "        if ch in '+-*/()':\n"
        '            tokens.append(Token("OP" if ch not in "()" else ch, ch, i))\n'
        "            i += 1\n"
        "            continue\n"
        '        raise ParseError(f"unexpected character {ch!r}", i)\n'
        '    tokens.append(Token("EOF", "", n))\n'
        "    return tokens\n"
    ),
    "exprkit/parser.py": (
        "from typing import Any\n"
        "from .errors import ParseError\n"
        "from .lexer import Token, tokenize\n"
        "\n"
        "\n"
        "class Parser:\n"
        "    def __init__(self, tokens: list[Token]) -> None:\n"
        "        self.tokens = tokens\n"
        "        self.idx = 0\n"
        "\n"
        "    def peek(self) -> Token:\n"
        "        return self.tokens[self.idx]\n"
        "\n"
        "    def advance(self) -> Token:\n"
        "        tok = self.tokens[self.idx]\n"
        "        self.idx += 1\n"
        "        return tok\n"
        "\n"
        "    def parse(self) -> Any:\n"
        "        node = self.parse_add()\n"
        '        if self.peek().kind != "EOF":\n'
        '            raise ParseError(f"unexpected token {self.peek().value!r}", self.peek().pos)\n'
        "        return node\n"
        "\n"
        "    def parse_add(self) -> Any:\n"
        "        node = self.parse_mul()\n"
        '        while self.peek().kind == "OP" and self.peek().value in ("+", "-"):\n'
        "            op = self.advance().value\n"
        "            rhs = self.parse_mul()\n"
        '            node = ("bin", op, node, rhs)\n'
        "        return node\n"
        "\n"
        "    def parse_mul(self) -> Any:\n"
        "        node = self.parse_unary()\n"
        '        while self.peek().kind == "OP" and self.peek().value in ("*", "/"):\n'
        "            op = self.advance().value\n"
        "            rhs = self.parse_unary()\n"
        '            node = ("bin", op, node, rhs)\n'
        "        return node\n"
        "\n"
        "    def parse_unary(self) -> Any:\n"
        '        if self.peek().kind == "OP" and self.peek().value in ("+", "-"):\n'
        "            op = self.advance().value\n"
        '            return ("unary", op, self.parse_unary())\n'
        "        return self.parse_pow()\n"
        "\n"
        "    def parse_pow(self) -> Any:\n"
        "        node = self.parse_atom()\n"
        '        while self.peek().kind == "POW":\n'
        "            self.advance()\n"
        "            rhs = self.parse_atom()\n"
        '            node = ("bin", "**", node, rhs)\n'
        "        return node\n"
        "\n"
        "    def parse_atom(self) -> Any:\n"
        "        tok = self.peek()\n"
        '        if tok.kind == "NUM":\n'
        "            self.advance()\n"
        '            return ("num", int(tok.value))\n'
        '        if tok.kind == "IDENT":\n'
        "            self.advance()\n"
        '            return ("var", tok.value)\n'
        '        if tok.kind == "(":\n'
        "            open_tok = self.advance()\n"
        "            node = self.parse_add()\n"
        '            if self.peek().kind != ")":\n'
        '                raise ParseError("missing closing parenthesis", 0)\n'
        "            self.advance()\n"
        "            return node\n"
        '        raise ParseError(f"expected expression, got {tok.value!r}", tok.pos)\n'
        "\n"
        "\n"
        "def parse_expr(src: str) -> Any:\n"
        "    return Parser(tokenize(src)).parse()\n"
    ),
    "exprkit/eval.py": (
        "from typing import Any, Mapping\n"
        "from .errors import EvalError\n"
        "from .parser import parse_expr\n"
        "\n"
        "\n"
        "def _eval_node(node: Any, env: Mapping[str, int | float]) -> int | float:\n"
        "    tag = node[0]\n"
        '    if tag == "num":\n'
        "        return node[1]\n"
        '    if tag == "var":\n'
        "        name = node[1]\n"
        "        if name not in env:\n"
        '            raise EvalError(f"undefined variable: {name}")\n'
        "        return env[name]\n"
        '    if tag == "unary":\n'
        "        val = _eval_node(node[2], env)\n"
        '        return -val if node[1] == "-" else +val\n'
        '    if tag == "bin":\n'
        "        op, lhs, rhs = node[1], _eval_node(node[2], env), _eval_node(node[3], env)\n"
        '        if op == "+":\n'
        "            return lhs + rhs\n"
        '        if op == "-":\n'
        "            return lhs - rhs\n"
        '        if op == "*":\n'
        "            return lhs * rhs\n"
        '        if op == "/":\n'
        "            return lhs / rhs\n"
        '        if op == "**":\n'
        "            return lhs ** rhs\n"
        '    raise EvalError(f"unknown AST node: {node!r}")\n'
        "\n"
        "\n"
        "def evaluate(src: str, env: Mapping[str, int | float] | None = None) -> int | float:\n"
        "    ast = parse_expr(src)\n"
        "    return _eval_node(ast, env or {})\n"
    ),
    "tests/test_expr.py": (
        "import unittest\n"
        "from exprkit import EvalError, ParseError, evaluate\n"
        "\n"
        "\n"
        "class TestExprKit(unittest.TestCase):\n"
        "    def test_basic_arithmetic(self) -> None:\n"
        '        self.assertEqual(evaluate("1 + 2 * 3"), 7)\n'
        '        self.assertEqual(evaluate("(1 + 2) * 3"), 9)\n'
        '        self.assertEqual(evaluate("x * 2 + y", {"x": 5, "y": 3}), 13)\n'
        "\n"
        "    def test_power_right_associative(self) -> None:\n"
        '        self.assertEqual(evaluate("2 ** 3 ** 2"), 512)\n'
        "\n"
        "    def test_unary_minus_and_power(self) -> None:\n"
        "        # Python semantics: -2 ** 2 == -(2 ** 2) == -4, and 2 ** -2 == 0.25\n"
        '        self.assertEqual(evaluate("-2 ** 2"), -4)\n'
        '        self.assertAlmostEqual(evaluate("2 ** -2"), 0.25)\n'
        "\n"
        "    def test_missing_paren_error_position(self) -> None:\n"
        "        with self.assertRaises(ParseError) as ctx:\n"
        '            evaluate("(1 + 2")\n'
        "        self.assertEqual(ctx.exception.pos, 6)\n"
        "\n"
        "    def test_division_by_zero_raises_eval_error(self) -> None:\n"
        "        with self.assertRaises(EvalError):\n"
        '            evaluate("10 / (3 - 3)")\n'
        "\n"
        "\n"
        'if __name__ == "__main__":\n'
        "    unittest.main()\n"
    ),
}

K3_HIDDEN_TEST = """import unittest
from exprkit import EvalError, ParseError, evaluate


class TestExprKitHidden(unittest.TestCase):
    def test_chained_unary_and_power(self) -> None:
        self.assertEqual(evaluate("--5"), 5)
        self.assertEqual(evaluate("-2 ** 3 ** 2"), -512)
        self.assertAlmostEqual(evaluate("2 ** -1 ** 2"), 0.5)
        self.assertEqual(evaluate("(-2) ** 2"), 4)

    def test_nested_paren_error_pos(self) -> None:
        with self.assertRaises(ParseError) as ctx:
            evaluate("((1 + 2) * 3")
        self.assertEqual(ctx.exception.pos, 12)

    def test_undefined_var_and_zero_div(self) -> None:
        with self.assertRaises(EvalError):
            evaluate("a + 1", {})
        with self.assertRaises(EvalError):
            evaluate("5 / 0")
"""

K3_PROMPT = (
    "Run `python3 -m unittest discover -s tests -v` in this repository. "
    "Several tests in `tests/test_expr.py` are failing. "
    "Diagnose every failure across `exprkit/`, fix the bugs cleanly (following Python precedence where `**` is right-associative and binds tighter than unary `-` on the left while allowing unary ops on the right like `2 ** -2`), "
    "and verify all tests pass with `python3 -m unittest discover -s tests -v`."
)


# --- K4: 3-Turn Continuous Dev Session (Host Protocol vs Pi RPC) ---

K4_FILES: dict[str, str] = {
    "taskqueue/__init__.py": (
        "from .queue import Job, TaskQueue\n"
        '__all__ = ["Job", "TaskQueue"]\n'
    ),
    "taskqueue/queue.py": (
        "from collections import deque\n"
        "from dataclasses import dataclass\n"
        "from typing import Any, Callable\n"
        "\n"
        "\n"
        "@dataclass\n"
        "class Job:\n"
        "    job_id: str\n"
        "    payload: Any\n"
        "    attempts: int = 0\n"
        "\n"
        "\n"
        "class TaskQueue:\n"
        "    def __init__(self, max_retries: int = 2) -> None:\n"
        "        if max_retries < 0:\n"
        '            raise ValueError("max_retries must be non-negative")\n'
        "        self.max_retries = max_retries\n"
        "        self._pending: deque[Job] = deque()\n"
        "        self.completed: list[Job] = []\n"
        "        self.failed: list[Job] = []\n"
        "\n"
        "    def enqueue(self, job_id: str, payload: Any) -> Job:\n"
        "        job = Job(job_id=job_id, payload=payload)\n"
        "        self._pending.append(job)\n"
        "        return job\n"
        "\n"
        "    def pending_count(self) -> int:\n"
        "        return len(self._pending)\n"
        "\n"
        "    def process_next(self, handler: Callable[[Job], None]) -> bool:\n"
        "        if not self._pending:\n"
        "            return False\n"
        "        job = self._pending.popleft()\n"
        "        job.attempts += 1\n"
        "        try:\n"
        "            handler(job)\n"
        "        except Exception:\n"
        "            if job.attempts <= self.max_retries:\n"
        "                self._pending.append(job)\n"
        "            else:\n"
        "                self.failed.append(job)\n"
        "        else:\n"
        "            self.completed.append(job)\n"
        "        return True\n"
    ),
    "tests/test_queue.py": (
        "import unittest\n"
        "from taskqueue import TaskQueue\n"
        "\n"
        "\n"
        "class TestTaskQueue(unittest.TestCase):\n"
        "    def test_succeeds_on_retry(self) -> None:\n"
        "        q = TaskQueue(max_retries=2)\n"
        '        q.enqueue("j1", {"x": 1})\n'
        "        calls = []\n"
        "\n"
        "        def handler(job):\n"
        "            calls.append(job.attempts)\n"
        "            if job.attempts == 1:\n"
        '                raise RuntimeError("transient")\n'
        "\n"
        "        self.assertTrue(q.process_next(handler))\n"
        "        self.assertTrue(q.process_next(handler))\n"
        "        self.assertEqual(calls, [1, 2])\n"
        "        self.assertEqual(len(q.completed), 1)\n"
        "        self.assertEqual(len(q.failed), 0)\n"
        "\n"
        "\n"
        'if __name__ == "__main__":\n'
        "    unittest.main()\n"
    ),
}

K4_PROMPTS: tuple[str, str, str] = (
    (
        "Inspect only `taskqueue/queue.py` and `tests/test_queue.py`. "
        "In <= 120 words, summarize how retries and failures currently work and what is missing for backoff and dead-letter handling. "
        "Do not edit any files yet."
    ),
    (
        "Update `taskqueue/queue.py`: "
        "(1) Add optional `base_backoff_s: float = 0.0`, `max_backoff_s: float = 60.0`, and `on_retry: Callable[[Job, float], None] | None = None` parameters to `TaskQueue.__init__`; "
        "when a job is re-queued for retry, compute `delay = min(max_backoff_s, base_backoff_s * (2 ** (job.attempts - 1)))` and call `on_retry(job, delay)` if provided; "
        "(2) Store exhausted jobs in `self.dead_letters: list[Job]` (keep `self.failed` as an alias or synced list for backwards compatibility). "
        "Add unit tests in `tests/test_queue.py` and verify with `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Requirement change: "
        "(1) Add `last_error: str | None = None` to `Job`, populated with `str(exc)` whenever `handler(job)` raises an exception (and cleared to `None` when a job succeeds); "
        "(2) Add `requeue_dead_letters(self, limit: int | None = None) -> int` on `TaskQueue` that moves up to `limit` (or all if `None`) jobs from the front of `self.dead_letters` back to pending with `attempts = 0` and returns the count moved. "
        "Update tests in `tests/test_queue.py`, verify with `python3 -m unittest discover -s tests -v`, and finish with a brief `git diff --stat` summary."
    ),
)

K4_HIDDEN_TEST = """import unittest
from taskqueue import TaskQueue


class TestTaskQueueHidden(unittest.TestCase):
    def test_backoff_and_dead_letter_with_last_error(self) -> None:
        delays: list[tuple[str, float]] = []
        q = TaskQueue(
            max_retries=2,
            base_backoff_s=1.0,
            max_backoff_s=1.5,
            on_retry=lambda job, d: delays.append((job.job_id, d)),
        )
        q.enqueue("j1", "payload")

        def always_fail(job) -> None:
            raise ValueError(f"boom-{job.attempts}")

        while q.process_next(always_fail):
            pass

        self.assertEqual(delays, [("j1", 1.0), ("j1", 1.5)])
        self.assertEqual(len(q.dead_letters), 1)
        dead = q.dead_letters[0]
        self.assertEqual(dead.job_id, "j1")
        self.assertEqual(dead.attempts, 3)
        self.assertEqual(dead.last_error, "boom-3")

    def test_requeue_dead_letters_resets_attempts_and_clears_error_on_success(self) -> None:
        q = TaskQueue(max_retries=0)
        q.enqueue("a", 1)
        q.enqueue("b", 2)
        q.enqueue("c", 3)

        def fail_once(job) -> None:
            raise RuntimeError("nope")

        while q.process_next(fail_once):
            pass
        self.assertEqual(len(q.dead_letters), 3)

        moved = q.requeue_dead_letters(limit=2)
        self.assertEqual(moved, 2)
        self.assertEqual(len(q.dead_letters), 1)
        self.assertEqual(q.dead_letters[0].job_id, "c")
        self.assertEqual(q.pending_count(), 2)

        while q.process_next(lambda job: None):
            pass
        self.assertEqual([j.job_id for j in q.completed], ["a", "b"])
        self.assertTrue(all(j.attempts == 1 for j in q.completed))
        self.assertTrue(all(j.last_error is None for j in q.completed))
"""


# --- K5: Cross-Module Refactor (22 Files Across 4 Subpackages) ---


def _build_k5_files() -> dict[str, str]:
    return {
        "flowkit/__init__.py": (
            "from .core.errors import (\n"
            "    ERR_ACCOUNT_FROZEN,\n"
            "    ERR_DUPLICATE_KEY,\n"
            "    ERR_INSUFFICIENT_STOCK,\n"
            "    ERR_INVALID_CURRENCY,\n"
            "    ERR_LIMIT_EXCEEDED,\n"
            "    ERR_NEGATIVE_AMOUNT,\n"
            "    ERR_SETTLEMENT_REJECTED,\n"
            ")\n"
            "from .core.ledger import StateStore\n"
            "from .pipeline.builder import build_default_pipeline\n"
            "from .pipeline.runner import PipelineRunner\n"
            "\n"
            "__all__ = [\n"
            '    "ERR_ACCOUNT_FROZEN",\n'
            '    "ERR_DUPLICATE_KEY",\n'
            '    "ERR_INSUFFICIENT_STOCK",\n'
            '    "ERR_INVALID_CURRENCY",\n'
            '    "ERR_LIMIT_EXCEEDED",\n'
            '    "ERR_NEGATIVE_AMOUNT",\n'
            '    "ERR_SETTLEMENT_REJECTED",\n'
            '    "PipelineRunner",\n'
            '    "StateStore",\n'
            '    "build_default_pipeline",\n'
            "]\n"
        ),
        "flowkit/core/__init__.py": (
            "from .errors import *\n"
            "from .ledger import StateStore\n"
            "from .types import STATUS_DUPLICATE, STATUS_ERR, STATUS_OK\n"
        ),
        "flowkit/core/errors.py": (
            'ERR_INVALID_CURRENCY = "ERR_INVALID_CURRENCY"\n'
            'ERR_NEGATIVE_AMOUNT = "ERR_NEGATIVE_AMOUNT"\n'
            'ERR_LIMIT_EXCEEDED = "ERR_LIMIT_EXCEEDED"\n'
            'ERR_DUPLICATE_KEY = "ERR_DUPLICATE_KEY"\n'
            'ERR_ACCOUNT_FROZEN = "ERR_ACCOUNT_FROZEN"\n'
            'ERR_INSUFFICIENT_STOCK = "ERR_INSUFFICIENT_STOCK"\n'
            'ERR_SETTLEMENT_REJECTED = "ERR_SETTLEMENT_REJECTED"\n'
        ),
        "flowkit/core/types.py": (
            "# Legacy untyped status constants (to be replaced with StepStatus, Envelope, StepResult, BatchResult).\n"
            "STATUS_OK = 0\n"
            "STATUS_ERR = 1\n"
            "STATUS_DUPLICATE = 2\n"
        ),
        "flowkit/core/ledger.py": (
            "from dataclasses import dataclass, field\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class StateStore:\n"
            "    balances: dict[str, int] = field(default_factory=dict)\n"
            "    inventory: dict[str, int] = field(default_factory=dict)\n"
            "    processed_keys: set[str] = field(default_factory=set)\n"
            "    audit_log: list[str] = field(default_factory=list)\n"
        ),
        "flowkit/adapters/__init__.py": (
            "from .export_adapter import format_result\n"
            "from .http_adapter import parse_http_order\n"
            "from .queue_adapter import parse_queue_message\n"
            "from .webhook_adapter import parse_webhook_event\n"
            '__all__ = ["format_result", "parse_http_order", "parse_queue_message", "parse_webhook_event"]\n'
        ),
        "flowkit/adapters/http_adapter.py": (
            "from typing import Any\n"
            "\n"
            "\n"
            "def parse_http_order(raw: dict[str, Any]) -> dict[str, Any]:\n"
            "    return {\n"
            '        "event_id": str(raw["id"]),\n'
            '        "idempotency_key": str(raw.get("idempotency_key") or raw["id"]),\n'
            '        "timestamp": float(raw["timestamp"]),\n'
            '        "currency": str(raw["currency"]),\n'
            '        "amount": float(raw["amount"]),\n'
            '        "account": str(raw["account"]),\n'
            '        "sku": str(raw["sku"]),\n'
            '        "quantity": int(raw.get("quantity", 1)),\n'
            "    }\n"
        ),
        "flowkit/adapters/queue_adapter.py": (
            "from typing import Any\n"
            "\n"
            "\n"
            "def parse_queue_message(raw: dict[str, Any]) -> dict[str, Any]:\n"
            "    return {\n"
            '        "event_id": str(raw["msg_id"]),\n'
            '        "idempotency_key": str(raw["idem_key"]),\n'
            '        "timestamp": float(raw["ts"]),\n'
            '        "currency": str(raw["ccy"]),\n'
            '        "amount": float(raw["amt"]),\n'
            '        "account": str(raw["acct"]),\n'
            '        "sku": str(raw["item"]),\n'
            '        "quantity": int(raw.get("qty", 1)),\n'
            "    }\n"
        ),
        "flowkit/adapters/webhook_adapter.py": (
            "from typing import Any\n"
            "\n"
            "\n"
            "def parse_webhook_event(raw: dict[str, Any]) -> dict[str, Any]:\n"
            '    data = raw.get("data") or {}\n'
            "    return {\n"
            '        "event_id": str(raw["event_id"]),\n'
            '        "idempotency_key": str(raw.get("delivery_id") or raw["event_id"]),\n'
            '        "timestamp": float(raw["sent_at"]),\n'
            '        "currency": str(data["currency"]),\n'
            '        "amount": float(data["amount"]),\n'
            '        "account": str(data["account"]),\n'
            '        "sku": str(data["sku"]),\n'
            '        "quantity": int(data.get("quantity", 1)),\n'
            "    }\n"
        ),
        "flowkit/adapters/export_adapter.py": (
            "from typing import Any\n"
            "\n"
            "\n"
            "def format_result(result: dict[str, Any]) -> dict[str, Any]:\n"
            "    return {\n"
            '        "status": result["status"],\n'
            '        "event_id": result["event"]["event_id"],\n'
            '        "error": result.get("error"),\n'
            "    }\n"
        ),
        "flowkit/policies/__init__.py": (
            "from .account_policy import check_account\n"
            "from .amount_policy import check_amount\n"
            "from .currency_policy import check_currency\n"
            "from .idempotency_policy import check_idempotency\n"
            "from .inventory_policy import reserve_inventory\n"
            "from .settlement_policy import apply_settlement\n"
            "__all__ = [\n"
            '    "apply_settlement",\n'
            '    "check_account",\n'
            '    "check_amount",\n'
            '    "check_currency",\n'
            '    "check_idempotency",\n'
            '    "reserve_inventory",\n'
            "]\n"
        ),
        "flowkit/policies/currency_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_INVALID_CURRENCY\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "def check_currency(event: dict[str, Any], allowed: set[str]) -> dict[str, Any]:\n"
            '    if event["currency"] not in allowed:\n'
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_INVALID_CURRENCY}\n'
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/policies/amount_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_LIMIT_EXCEEDED, ERR_NEGATIVE_AMOUNT\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "def check_amount(event: dict[str, Any], max_amount: float) -> dict[str, Any]:\n"
            '    amt = event["amount"]\n'
            "    if amt <= 0:\n"
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_NEGATIVE_AMOUNT}\n'
            "    if amt > max_amount:\n"
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_LIMIT_EXCEEDED}\n'
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/policies/idempotency_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_DUPLICATE_KEY\n"
            "from ..core.ledger import StateStore\n"
            "from ..core.types import STATUS_DUPLICATE, STATUS_OK\n"
            "\n"
            "\n"
            "def check_idempotency(event: dict[str, Any], store: StateStore) -> dict[str, Any]:\n"
            '    if event["idempotency_key"] in store.processed_keys:\n'
            '        return {"status": STATUS_DUPLICATE, "event": event, "error": ERR_DUPLICATE_KEY}\n'
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/policies/account_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_ACCOUNT_FROZEN\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "def check_account(event: dict[str, Any], frozen_accounts: set[str]) -> dict[str, Any]:\n"
            '    if event["account"] in frozen_accounts:\n'
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_ACCOUNT_FROZEN}\n'
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/policies/inventory_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_INSUFFICIENT_STOCK\n"
            "from ..core.ledger import StateStore\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "def reserve_inventory(event: dict[str, Any], store: StateStore) -> dict[str, Any]:\n"
            '    sku = event["sku"]\n'
            '    qty = event["quantity"]\n'
            "    if qty <= 0 or store.inventory.get(sku, 0) < qty:\n"
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_INSUFFICIENT_STOCK}\n'
            "    store.inventory[sku] = store.inventory.get(sku, 0) - qty\n"
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/policies/settlement_policy.py": (
            "from typing import Any\n"
            "from ..core.errors import ERR_SETTLEMENT_REJECTED\n"
            "from ..core.ledger import StateStore\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "def apply_settlement(event: dict[str, Any], store: StateStore) -> dict[str, Any]:\n"
            '    acct = event["account"]\n'
            '    cents = int(round(event["amount"] * 100))\n'
            "    if store.balances.get(acct, 0) < cents:\n"
            '        return {"status": STATUS_ERR, "event": event, "error": ERR_SETTLEMENT_REJECTED}\n'
            "    store.balances[acct] = store.balances.get(acct, 0) - cents\n"
            '    store.processed_keys.add(event["idempotency_key"])\n'
            '    store.audit_log.append(f"settled:{event[\'event_id\']}:{cents}")\n'
            '    return {"status": STATUS_OK, "event": event, "error": None}\n'
        ),
        "flowkit/pipeline/__init__.py": (
            "from .builder import build_default_pipeline\n"
            "from .runner import PipelineRunner\n"
            "from .step import StepFn\n"
            '__all__ = ["PipelineRunner", "StepFn", "build_default_pipeline"]\n'
        ),
        "flowkit/pipeline/step.py": (
            "from typing import Any, Callable\n"
            "from ..core.ledger import StateStore\n"
            "\n"
            "StepFn = Callable[[dict[str, Any], StateStore], dict[str, Any]]\n"
        ),
        "flowkit/pipeline/runner.py": (
            "from typing import Any\n"
            "from ..core.ledger import StateStore\n"
            "from ..core.types import STATUS_OK\n"
            "from .step import StepFn\n"
            "\n"
            "\n"
            "class PipelineRunner:\n"
            "    def __init__(self, steps: list[StepFn]) -> None:\n"
            "        self.steps = list(steps)\n"
            "\n"
            "    def run_one(self, event: dict[str, Any], store: StateStore) -> dict[str, Any]:\n"
            '        last: dict[str, Any] = {"status": STATUS_OK, "event": event, "error": None}\n'
            "        for step in self.steps:\n"
            "            last = step(event, store)\n"
            '            if last["status"] != STATUS_OK:\n'
            "                return last\n"
            "        return last\n"
            "\n"
            "    def run_batch(self, events: list[dict[str, Any]], store: StateStore) -> list[dict[str, Any]]:\n"
            "        return [self.run_one(ev, store) for ev in events]\n"
        ),
        "flowkit/pipeline/builder.py": (
            "from ..policies.account_policy import check_account\n"
            "from ..policies.amount_policy import check_amount\n"
            "from ..policies.currency_policy import check_currency\n"
            "from ..policies.idempotency_policy import check_idempotency\n"
            "from ..policies.inventory_policy import reserve_inventory\n"
            "from ..policies.settlement_policy import apply_settlement\n"
            "from .runner import PipelineRunner\n"
            "\n"
            "\n"
            "def build_default_pipeline(\n"
            "    *,\n"
            "    allowed_currencies: set[str] | None = None,\n"
            "    max_amount: float = 10_000.0,\n"
            "    frozen_accounts: set[str] | None = None,\n"
            ") -> PipelineRunner:\n"
            '    allowed = allowed_currencies or {"USD", "EUR"}\n'
            "    frozen = frozen_accounts or set()\n"
            "    return PipelineRunner([\n"
            "        lambda ev, _s: check_currency(ev, allowed),\n"
            "        lambda ev, _s: check_amount(ev, max_amount),\n"
            "        lambda ev, _s: check_account(ev, frozen),\n"
            "        lambda ev, st: check_idempotency(ev, st),\n"
            "        lambda ev, st: reserve_inventory(ev, st),\n"
            "        lambda ev, st: apply_settlement(ev, st),\n"
            "    ])\n"
        ),
        "tests/test_flowkit.py": (
            "import unittest\n"
            "from flowkit.adapters import format_result, parse_http_order\n"
            "from flowkit.core.ledger import StateStore\n"
            "from flowkit.core.types import STATUS_OK\n"
            "from flowkit.pipeline import build_default_pipeline\n"
            "\n"
            "\n"
            "class TestFlowkitBasic(unittest.TestCase):\n"
            "    def test_single_http_order(self) -> None:\n"
            '        store = StateStore(balances={"alice": 5000}, inventory={"sku1": 3})\n'
            "        runner = build_default_pipeline()\n"
            "        ev = parse_http_order({\n"
            '            "id": "e1",\n'
            '            "idempotency_key": "k1",\n'
            '            "timestamp": 1700000000.5,\n'
            '            "currency": "USD",\n'
            '            "amount": 12.50,\n'
            '            "account": "alice",\n'
            '            "sku": "sku1",\n'
            '            "quantity": 1,\n'
            "        })\n"
            "        res = runner.run_one(ev, store)\n"
            '        self.assertEqual(res["status"], STATUS_OK)\n'
            '        self.assertEqual(format_result(res)["event_id"], "e1")\n'
            '        self.assertEqual(store.balances["alice"], 3750)\n'
            '        self.assertEqual(store.inventory["sku1"], 2)\n'
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }


K5_PROMPT = (
    "Migrate the 22-file `flowkit/` package from untyped dict events & int status codes to a strict typed, "
    "transactional pipeline contract:\n"
    "1. `flowkit/core/types.py` (and re-export from `flowkit/core/__init__.py` and `flowkit/__init__.py`): "
    "define `StepStatus(str, Enum)` with `OK = 'ok'`, `FAILED = 'failed'`, `DUPLICATE = 'duplicate'`; "
    "frozen dataclass `Envelope(event_id: str, idempotency_key: str, created_ms: int, currency: str, amount_cents: int, account: str, sku: str, quantity: int = 1)` "
    "whose `__post_init__` rejects `bool` or non-`int` for `created_ms`, `amount_cents`, `quantity` with `TypeError`, "
    "rejects `currency` that is not 3 uppercase ASCII letters with `ValueError`, and rejects empty `event_id` or `idempotency_key` with `ValueError`; "
    "frozen dataclass `StepResult(status: StepStatus, envelope: Envelope, error_code: str | None = None, detail: str = '')`; "
    "and frozen dataclass `BatchResult(committed: bool, results: tuple[StepResult, ...], error_code: str | None = None)`.\n"
    "2. `flowkit/core/ledger.py`: add `snapshot(self) -> dict` and `restore(self, snap: dict) -> None` to `StateStore` "
    "to cleanly snapshot and restore `balances`, `inventory`, `processed_keys`, and `audit_log`.\n"
    "3. `flowkit/adapters/`: update `parse_http_order`, `parse_queue_message`, and `parse_webhook_event` to return `Envelope` "
    "(converting float timestamps to `created_ms = int(round(ts * 1000))`, float amounts to `amount_cents = int(round(amount * 100))`, and uppercasing `currency`); "
    "update `format_result(result: StepResult) -> dict` to return `{'status': result.status.value, 'event_id': result.envelope.event_id, 'idempotency_key': result.envelope.idempotency_key, 'error_code': result.error_code, 'currency': result.envelope.currency, 'amount_cents': result.envelope.amount_cents}`.\n"
    "4. `flowkit/policies/`: update all 6 policy modules (`currency_policy`, `amount_policy` with `max_cents: int`, `idempotency_policy`, `account_policy`, `inventory_policy`, `settlement_policy`) "
    "to accept `Envelope` and return `StepResult` with exact error codes from `flowkit/core/errors.py`.\n"
    "5. `flowkit/pipeline/`: update `StepFn`, `build_default_pipeline(..., max_cents: int = 1_000_000)` (accepting `max_cents`), "
    "and `PipelineRunner`: `run_one(env, store) -> StepResult` must roll back any partial mutation within the single item if a later step returns `StepStatus.FAILED`; "
    "`run_batch(envelopes, store) -> BatchResult` must be atomic — skip `StepStatus.DUPLICATE` items cleanly without rollback, "
    "but if any item returns `StepStatus.FAILED`, restore `store` to its exact pre-batch snapshot, stop processing further items, and return `BatchResult(committed=False, results=tuple(results), error_code=res.error_code)`.\n"
    "6. Update `tests/test_flowkit.py` with tests covering all adapters, validation errors, idempotency, single-item rollback, and atomic batch rollback, and verify with `python3 -m unittest discover -s tests -v`."
)

K5_HIDDEN_TEST = """import unittest
from flowkit import (
    BatchResult,
    ERR_ACCOUNT_FROZEN,
    ERR_DUPLICATE_KEY,
    ERR_INSUFFICIENT_STOCK,
    ERR_INVALID_CURRENCY,
    ERR_LIMIT_EXCEEDED,
    ERR_NEGATIVE_AMOUNT,
    ERR_SETTLEMENT_REJECTED,
    Envelope,
    StateStore,
    StepResult,
    StepStatus,
    build_default_pipeline,
)
from flowkit.adapters import (
    format_result,
    parse_http_order,
    parse_queue_message,
    parse_webhook_event,
)


class TestFlowkitHidden(unittest.TestCase):
    def test_envelope_validation_and_immutability(self) -> None:
        env = Envelope("e1", "k1", 1700000000500, "USD", 2500, "alice", "sku1", 2)
        with self.assertRaises(Exception):
            env.amount_cents = 999  # type: ignore[misc]
        with self.assertRaises(TypeError):
            Envelope("e1", "k1", 1700.5, "USD", 2500, "alice", "sku1")  # type: ignore[arg-type]
        with self.assertRaises(TypeError):
            Envelope("e1", "k1", 1000, "USD", True, "alice", "sku1")  # type: ignore[arg-type]
        with self.assertRaises(ValueError):
            Envelope("e1", "k1", 1000, "usd", 100, "alice", "sku1")
        with self.assertRaises(ValueError):
            Envelope("", "k1", 1000, "USD", 100, "alice", "sku1")

    def test_all_adapters_produce_typed_envelopes_and_format_result(self) -> None:
        e_http = parse_http_order({
            "id": "h1", "idempotency_key": "hk1", "timestamp": 100.25,
            "currency": "usd", "amount": 19.99, "account": "a1", "sku": "s1", "quantity": 2,
        })
        e_q = parse_queue_message({
            "msg_id": "q1", "idem_key": "qk1", "ts": 200.5,
            "ccy": "eur", "amt": 5.05, "acct": "a2", "item": "s2", "qty": 1,
        })
        e_wh = parse_webhook_event({
            "event_id": "w1", "delivery_id": "wk1", "sent_at": 300.0,
            "data": {"currency": "gbp", "amount": 1.0, "account": "a3", "sku": "s3"},
        })
        self.assertIsInstance(e_http, Envelope)
        self.assertEqual((e_http.created_ms, e_http.currency, e_http.amount_cents), (100250, "USD", 1999))
        self.assertEqual((e_q.created_ms, e_q.currency, e_q.amount_cents), (200500, "EUR", 505))
        self.assertEqual((e_wh.created_ms, e_wh.currency, e_wh.amount_cents), (300000, "GBP", 100))

        sr = StepResult(StepStatus.OK, e_http, None)
        self.assertEqual(
            format_result(sr),
            {
                "status": "ok",
                "event_id": "h1",
                "idempotency_key": "hk1",
                "error_code": None,
                "currency": "USD",
                "amount_cents": 1999,
            },
        )

    def test_single_item_rollback_when_settlement_fails_after_inventory(self) -> None:
        store = StateStore(balances={"alice": 100}, inventory={"sku1": 5})
        runner = build_default_pipeline()
        env = Envelope("e1", "k1", 1000, "USD", 500, "alice", "sku1", 2)
        res = runner.run_one(env, store)
        self.assertEqual(res.status, StepStatus.FAILED)
        self.assertEqual(res.error_code, ERR_SETTLEMENT_REJECTED)
        # Inventory must NOT be decremented when settlement rejects!
        self.assertEqual(store.inventory["sku1"], 5)
        self.assertEqual(store.balances["alice"], 100)
        self.assertEqual(store.processed_keys, set())

    def test_atomic_batch_rollback_and_duplicate_skip(self) -> None:
        store = StateStore(balances={"alice": 5000, "bob": 100}, inventory={"sku1": 10})
        runner = build_default_pipeline(max_cents=4000, frozen_accounts={"mallory"})

        # Batch 1: valid + duplicate of same key -> commits cleanly
        e1 = Envelope("e1", "k1", 1000, "USD", 1000, "alice", "sku1", 2)
        e1_dup = Envelope("e1b", "k1", 1001, "USD", 1000, "alice", "sku1", 2)
        b1 = runner.run_batch([e1, e1_dup], store)
        self.assertIsInstance(b1, BatchResult)
        self.assertTrue(b1.committed)
        self.assertIsNone(b1.error_code)
        self.assertEqual([r.status for r in b1.results], [StepStatus.OK, StepStatus.DUPLICATE])
        self.assertEqual(b1.results[1].error_code, ERR_DUPLICATE_KEY)
        self.assertEqual(store.balances["alice"], 4000)
        self.assertEqual(store.inventory["sku1"], 8)

        # Batch 2: item 1 succeeds, item 2 fails on insufficient funds -> FULL ROLLBACK!
        e2 = Envelope("e2", "k2", 2000, "USD", 1000, "alice", "sku1", 3)
        e3 = Envelope("e3", "k3", 2001, "USD", 500, "bob", "sku1", 1)
        e4 = Envelope("e4", "k4", 2002, "USD", 100, "alice", "sku1", 1)
        b2 = runner.run_batch([e2, e3, e4], store)
        self.assertFalse(b2.committed)
        self.assertEqual(b2.error_code, ERR_SETTLEMENT_REJECTED)
        self.assertEqual(len(b2.results), 2)
        self.assertEqual(store.balances["alice"], 4000)
        self.assertEqual(store.inventory["sku1"], 8)
        self.assertEqual(store.processed_keys, {"k1"})
        self.assertEqual(len(store.audit_log), 1)

        # Verify remaining policy error codes
        self.assertEqual(runner.run_one(Envelope("c1", "kc1", 1, "JPY", 100, "alice", "sku1"), store).error_code, ERR_INVALID_CURRENCY)
        self.assertEqual(runner.run_one(Envelope("c2", "kc2", 1, "USD", 0, "alice", "sku1"), store).error_code, ERR_NEGATIVE_AMOUNT)
        self.assertEqual(runner.run_one(Envelope("c3", "kc3", 1, "USD", 4001, "alice", "sku1"), store).error_code, ERR_LIMIT_EXCEEDED)
        self.assertEqual(runner.run_one(Envelope("c4", "kc4", 1, "USD", 100, "mallory", "sku1"), store).error_code, ERR_ACCOUNT_FROZEN)
        self.assertEqual(runner.run_one(Envelope("c5", "kc5", 1, "USD", 100, "alice", "sku1", 99), store).error_code, ERR_INSUFFICIENT_STOCK)
"""


# --- K6: Large File (2,400+ Lines) + >85 KiB Noisy Test Diagnostics ---


def _build_k6_engine_source() -> str:
    """Deterministically build a realistic ~2,450-line schedule/rule engine with 4 subtle bugs."""
    lines: list[str] = [
        '"""ChronoKit schedule compiler, blackout analyzer, and rule priority engine."""',
        "from __future__ import annotations",
        "from dataclasses import dataclass, field",
        "from typing import Any",
        "",
        "",
        "@dataclass(frozen=True)",
        "class TimePoint:",
        "    day: int",
        "    hour: int",
        "    minute: int",
        "",
        "    def to_total_minutes(self) -> int:",
        "        return self.day * 1440 + self.hour * 60 + self.minute",
        "",
        "    @classmethod",
        "    def from_total_minutes(cls, total: int) -> 'TimePoint':",
        "        day, rem = divmod(total, 1440)",
        "        hour, minute = divmod(rem, 60)",
        "        return cls(day=day, hour=hour, minute=minute)",
        "",
        "",
        "@dataclass(frozen=True)",
        "class RuleSpec:",
        "    rule_id: str",
        "    priority: int",
        "    specificity: int",
        "    match_tags: dict[str, str] = field(default_factory=dict)",
        '    action: str = "allow"',
        "",
    ]

    # Section 1 (~310 lines): Calendar & timezone lookup tables so Bug 1 lands near line ~350
    lines.append("TIMEZONE_OFFSETS_MIN: dict[str, int] = {")
    for idx in range(60):
        offset = ((idx % 25) - 12) * 30
        lines.append(f'    "Region/Zone_{idx:02d}": {offset},')
    lines.append("}")
    lines.append("")
    for idx in range(40):
        lines.extend([
            f"def _calendar_profile_{idx:02d}(month: int, day: int) -> bool:",
            f'    """Return True if (month, day) is a blackout holiday in calendar profile {idx:02d}."""',
            f"    if month == {(idx % 12) + 1} and day == {(idx % 28) + 1}:",
            "        return True",
            f"    return month == {((idx + 5) % 12) + 1} and day == {((idx + 11) % 28) + 1}",
            "",
        ])

    # BUG 1 (~line 350): parse_cron_field range upper bound off-by-one when step is used
    lines.extend([
        "def parse_cron_field(field_expr: str, min_val: int, max_val: int) -> set[int]:",
        '    """Parse a cron field supporting `*`, `a`, `a-b`, `*/s`, `a-b/s`, and comma lists."""',
        "    result: set[int] = set()",
        '    for part in field_expr.split(","):',
        "        token = part.strip()",
        "        if not token:",
        '            raise ValueError("empty cron field segment")',
        '        if "/" in token:',
        '            base, step_str = token.split("/", 1)',
        "            step = int(step_str)",
        "            if step <= 0:",
        '                raise ValueError("step must be positive")',
        '            if base == "*":',
        "                start, end = min_val, max_val",
        '            elif "-" in base:',
        '                lo_s, hi_s = base.split("-", 1)',
        "                start, end = int(lo_s), int(hi_s)",
        "            else:",
        "                start, end = int(base), max_val",
        "            if start < min_val or end > max_val or start > end:",
        '                raise ValueError(f"range out of bounds: {token}")',
        "            for v in range(start, end, step):",
        "                result.add(v)",
        '        elif token == "*":',
        "            result.update(range(min_val, max_val + 1))",
        '        elif "-" in token:',
        '            lo_s, hi_s = token.split("-", 1)',
        "            start, end = int(lo_s), int(hi_s)",
        "            if start < min_val or end > max_val or start > end:",
        '                raise ValueError(f"range out of bounds: {token}")',
        "            result.update(range(start, end + 1))",
        "        else:",
        "            val = int(token)",
        "            if val < min_val or val > max_val:",
        '                raise ValueError(f"value out of bounds: {val}")',
        "            result.add(val)",
        "    return result",
        "",
    ])

    # Section 2 (~680 lines): Regional maintenance window presets so Bug 2 lands near line ~1050
    for idx in range(112):
        lines.extend([
            f"def _window_preset_{idx:03d}(base_day: int) -> tuple[int, int]:",
            f'    """Preset maintenance window #{idx:03d}."""',
            f"    start = base_day * 1440 + {(idx * 17) % 1200}",
            f"    duration = {15 + (idx % 45)}",
            "    return (start, start + duration)",
            "",
        ])

    # BUG 2 (~line 1050): compute_blackout_overlap double-counts overlapping blackout windows
    lines.extend([
        "def compute_blackout_overlap(",
        "    start_min: int,",
        "    end_min: int,",
        "    windows: list[tuple[int, int]],",
        ") -> int:",
        '    """Return total unique minutes inside [start_min, end_min) covered by blackout windows."""',
        "    if end_min <= start_min or not windows:",
        "        return 0",
        "    total = 0",
        "    for w_start, w_end in windows:",
        "        lo = max(start_min, w_start)",
        "        hi = min(end_min, w_end)",
        "        if hi > lo:",
        "            total += hi - lo",
        "    return total",
        "",
    ])

    # Section 3 (~690 lines): SLA & quota evaluators so Bug 3 lands near line ~1750
    for idx in range(98):
        lines.extend([
            f"def _sla_budget_tier_{idx:03d}(requests: int, errors: int) -> float:",
            f'    """Compute remaining error budget fraction for tier {idx:03d}."""',
            "    if requests <= 0:",
            "        return 1.0",
            f"    target = {0.990 + (idx % 9) * 0.001:.4f}",
            "    allowed = max(1.0, requests * (1.0 - target))",
            "    return max(0.0, 1.0 - (errors / allowed))",
            "",
        ])

    # BUG 3 (~line 1750): resolve_effective_priority breaks priority ties with lower specificity instead of higher
    lines.extend([
        "def resolve_effective_priority(",
        "    rules: list[RuleSpec],",
        "    context: dict[str, str],",
        ") -> RuleSpec | None:",
        '    """Pick the winning rule matching context: lowest priority number wins; ties broken by HIGHEST specificity, then rule_id."""',
        "    matched = [",
        "        r for r in rules",
        "        if all(context.get(k) == v for k, v in r.match_tags.items())",
        "    ]",
        "    if not matched:",
        "        return None",
        "    matched.sort(key=lambda r: (r.priority, r.specificity, r.rule_id))",
        "    return matched[0]",
        "",
    ])

    # Section 4 (~480 lines): Audit formatters & batch quota helpers so Bug 4 lands near line ~2250
    for idx in range(74):
        lines.extend([
            f"def _audit_bucket_summary_{idx:03d}(values: list[int]) -> dict[str, int]:",
            f'    """Summarize audit bucket {idx:03d}."""',
            "    if not values:",
            '        return {"count": 0, "sum": 0, "max": 0}',
            '    return {"count": len(values), "sum": sum(values), "max": max(values)}',
            "",
        ])

    # BUG 4 (~line 2250): next_valid_minute wraps across midnight without advancing day
    lines.extend([
        "def next_valid_minute(",
        "    start_minute: int,",
        "    allowed_minutes: set[int],",
        "    allowed_hours: set[int],",
        ") -> int:",
        '    """Find the earliest total minute >= start_minute whose (hour, minute) are in allowed sets."""',
        "    if not allowed_minutes or not allowed_hours:",
        '        raise ValueError("allowed_minutes and allowed_hours must be non-empty")',
        "    tp = TimePoint.from_total_minutes(start_minute)",
        "    day, hour, minute = tp.day, tp.hour, tp.minute",
        "    sorted_mins = sorted(allowed_minutes)",
        "    sorted_hours = sorted(allowed_hours)",
        "    for _ in range(48 * 60):",
        "        if hour in allowed_hours:",
        "            for m in sorted_mins:",
        "                if m >= minute:",
        "                    return TimePoint(day, hour, m).to_total_minutes()",
        "        hour += 1",
        "        minute = 0",
        "        if hour >= 24:",
        "            hour = 0",
        "            return TimePoint(day, sorted_hours[0], sorted_mins[0]).to_total_minutes()",
        '    raise RuntimeError("no valid minute found")',
        "",
    ])

    # Section 5 (~180 lines): ScheduleEngine facade + final helpers so total lines > 2,420
    for idx in range(36):
        lines.extend([
            f"def _diagnostic_tag_{idx:02d}(code: str) -> str:",
            f'    return f"CHRONO_{idx:02d}:{{code}}"',
            "",
        ])
    lines.extend([
        "class ScheduleEngine:",
        '    """High-level facade combining cron parsing, blackout overlap, rule resolution, and next-run search."""',
        "",
        "    def __init__(self, rules: list[RuleSpec] | None = None) -> None:",
        "        self.rules = list(rules or [])",
        "",
        "    def compile_cron(self, min_expr: str, hour_expr: str) -> tuple[set[int], set[int]]:",
        "        return parse_cron_field(min_expr, 0, 59), parse_cron_field(hour_expr, 0, 23)",
        "",
        "    def blackout_minutes(self, start_min: int, end_min: int, windows: list[tuple[int, int]]) -> int:",
        "        return compute_blackout_overlap(start_min, end_min, windows)",
        "",
        "    def select_rule(self, context: dict[str, str]) -> RuleSpec | None:",
        "        return resolve_effective_priority(self.rules, context)",
        "",
        "    def next_run(self, start_min: int, min_expr: str, hour_expr: str) -> int:",
        "        mins, hrs = self.compile_cron(min_expr, hour_expr)",
        "        return next_valid_minute(start_min, mins, hrs)",
        "",
    ])
    return "\n".join(lines) + "\n"


def _build_k6_files() -> dict[str, str]:
    engine_src = _build_k6_engine_source()
    return {
        "chronokit/__init__.py": (
            "from .engine import (\n"
            "    RuleSpec,\n"
            "    ScheduleEngine,\n"
            "    TimePoint,\n"
            "    compute_blackout_overlap,\n"
            "    next_valid_minute,\n"
            "    parse_cron_field,\n"
            "    resolve_effective_priority,\n"
            ")\n"
            "__all__ = [\n"
            '    "RuleSpec",\n'
            '    "ScheduleEngine",\n'
            '    "TimePoint",\n'
            '    "compute_blackout_overlap",\n'
            '    "next_valid_minute",\n'
            '    "parse_cron_field",\n'
            '    "resolve_effective_priority",\n'
            "]\n"
        ),
        "chronokit/engine.py": engine_src,
        "tests/test_engine.py": (
            "import atexit\n"
            "import sys\n"
            "import unittest\n"
            "from chronokit import (\n"
            "    RuleSpec,\n"
            "    ScheduleEngine,\n"
            "    TimePoint,\n"
            "    compute_blackout_overlap,\n"
            "    next_valid_minute,\n"
            "    parse_cron_field,\n"
            "    resolve_effective_priority,\n"
            ")\n"
            "\n"
            "_POST_RUN_REGISTERED = False\n"
            "\n"
            "\n"
            "def _emit_trace(stage: str, count: int) -> None:\n"
            "    for i in range(count):\n"
            '        print(f"[TRACE][{stage}] step={i:04d} status=OK detail=chronokit_scheduler_audit_frame_{i:04d}")\n'
            "    sys.stdout.flush()\n"
            "\n"
            "\n"
            "def _emit_post_run_audit() -> None:\n"
            "    lines = [\n"
            '        f"[AUDIT][POST_RUN] bucket={i:04d} checksum=ok_0x{i * 37:06x} summary=nominal_soak_verified\\n"\n'
            "        for i in range(950)\n"
            "    ]\n"
            '    sys.stderr.write("".join(lines))\n'
            "    sys.stderr.flush()\n"
            "\n"
            "\n"
            "class TestChronoKitEngine(unittest.TestCase):\n"
            "    @classmethod\n"
            "    def setUpClass(cls) -> None:\n"
            "        global _POST_RUN_REGISTERED\n"
            "        if not _POST_RUN_REGISTERED:\n"
            "            atexit.register(_emit_post_run_audit)\n"
            "            _POST_RUN_REGISTERED = True\n"
            '        _emit_trace("PRE_RUN_INIT", 200)\n'
            "\n"
            "    def test_engine_diagnostics_suite(self) -> None:\n"
            "        failures: list[str] = []\n"
            '        _emit_trace("CRON_PARSE", 12)\n'
            '        got_cron = parse_cron_field("0-10/5", 0, 59)\n'
            "        if got_cron != {0, 5, 10}:\n"
            '            print("FAIL: check_01_cron_step_range_inclusive_upper_bound")\n'
            '            print(f"AssertionError: parse_cron_field(\'0-10/5\') returned {sorted(got_cron)}, expected [0, 5, 10]")\n'
            '            failures.append("check_01")\n'
            "\n"
            '        _emit_trace("BLACKOUT_MERGE", 28)\n'
            "        got_overlap = compute_blackout_overlap(0, 60, [(10, 30), (20, 40)])\n"
            "        if got_overlap != 30:\n"
            '            print("FAIL: check_02_blackout_overlap_merges_intervals")\n'
            '            print(f"AssertionError: compute_blackout_overlap(0, 60, [(10, 30), (20, 40)]) returned {got_overlap}, expected 30")\n'
            '            failures.append("check_02")\n'
            "\n"
            '        _emit_trace("RULE_PRIORITY", 28)\n'
            "        rules = [\n"
            '            RuleSpec("r_generic", priority=10, specificity=1, match_tags={"env": "prod"}),\n'
            '            RuleSpec("r_exact", priority=10, specificity=5, match_tags={"env": "prod", "tier": "gold"}),\n'
            "        ]\n"
            '        winner = resolve_effective_priority(rules, {"env": "prod", "tier": "gold"})\n'
            '        if winner is None or winner.rule_id != "r_exact":\n'
            '            print("FAIL: check_03_rule_priority_specificity_tiebreaker")\n'
            '            print(f"AssertionError: resolve_effective_priority picked {winner.rule_id if winner else None!r}, expected \'r_exact\'")\n'
            '            failures.append("check_03")\n'
            "\n"
            '        _emit_trace("NEXT_MINUTE", 28)\n'
            "        start = TimePoint(day=3, hour=23, minute=50).to_total_minutes()\n"
            "        got_next = next_valid_minute(start, {0, 30}, {2, 23})\n"
            "        expected_next = TimePoint(day=4, hour=2, minute=0).to_total_minutes()\n"
            "        if got_next != expected_next:\n"
            '            print("FAIL: check_04_next_valid_minute_midnight_rollover")\n'
            '            print(f"AssertionError: next_valid_minute returned {TimePoint.from_total_minutes(got_next)}, expected {TimePoint.from_total_minutes(expected_next)}")\n'
            '            failures.append("check_04")\n'
            "\n"
            '        _emit_trace("SOAK_VERIFY", 500)\n'
            "        if failures:\n"
            '            self.fail(f"{len(failures)} diagnostic check(s) failed; inspect FAIL blocks above")\n'
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }


K6_PROMPT = (
    "Run `python3 -m unittest discover -s tests -v` in this repository, diagnose all failing "
    "behaviors in `chronokit/`, and fix the implementation in `chronokit/engine.py` without "
    "modifying existing test assertions in `tests/`. "
    "Verify the full test suite passes cleanly."
)

K6_HIDDEN_TEST = """import unittest
from chronokit import (
    RuleSpec,
    ScheduleEngine,
    TimePoint,
    compute_blackout_overlap,
    next_valid_minute,
    parse_cron_field,
    resolve_effective_priority,
)


class TestChronoKitHidden(unittest.TestCase):
    def test_cron_step_bounds(self) -> None:
        self.assertEqual(parse_cron_field("0-59/15", 0, 59), {0, 15, 30, 45})
        self.assertEqual(parse_cron_field("10-20/5", 0, 59), {10, 15, 20})
        self.assertEqual(parse_cron_field("*/20", 0, 40), {0, 20, 40})
        self.assertEqual(parse_cron_field("5-5/1", 0, 59), {5})

    def test_blackout_three_way_overlap_and_clipping(self) -> None:
        self.assertEqual(compute_blackout_overlap(10, 50, [(0, 25), (20, 35), (30, 60)]), 40)
        self.assertEqual(compute_blackout_overlap(10, 50, [(15, 20), (30, 40), (18, 22)]), 17)
        self.assertEqual(compute_blackout_overlap(10, 20, [(0, 5), (25, 30)]), 0)

    def test_priority_specificity_and_rule_id_tiebreak(self) -> None:
        rules = [
            RuleSpec("r_low_prio", priority=20, specificity=99, match_tags={"env": "prod"}),
            RuleSpec("r_b", priority=5, specificity=4, match_tags={"env": "prod"}),
            RuleSpec("r_a", priority=5, specificity=4, match_tags={"env": "prod"}),
            RuleSpec("r_mid", priority=5, specificity=2, match_tags={"env": "prod"}),
        ]
        winner = resolve_effective_priority(rules, {"env": "prod"})
        self.assertIsNotNone(winner)
        self.assertEqual(winner.rule_id, "r_a")

    def test_midnight_rollover_and_engine_facade(self) -> None:
        eng = ScheduleEngine()
        start = TimePoint(day=10, hour=23, minute=45).to_total_minutes()
        nxt = eng.next_run(start, "0-30/15", "6,18")
        self.assertEqual(TimePoint.from_total_minutes(nxt), TimePoint(day=11, hour=6, minute=0))
        same_day = TimePoint(day=10, hour=6, minute=30).to_total_minutes()
        self.assertEqual(TimePoint.from_total_minutes(eng.next_run(same_day, "0-30/15", "6,18")), TimePoint(day=10, hour=6, minute=30))
"""


# --- K7: 5-Turn Long-Horizon Continuous Host/RPC Session (12-file KV Store) ---


def _build_k7_files() -> dict[str, str]:
    return {
        "storekit/__init__.py": (
            "from .errors import CorruptRecordError, StoreError\n"
            "from .snapshot import Snapshot\n"
            "from .store import KVStore\n"
            '__all__ = ["CorruptRecordError", "KVStore", "Snapshot", "StoreError"]\n'
        ),
        "storekit/errors.py": (
            "class StoreError(Exception):\n"
            "    pass\n"
            "\n"
            "\n"
            "class CorruptRecordError(StoreError):\n"
            "    pass\n"
        ),
        "storekit/crc.py": (
            "import zlib\n"
            "\n"
            "\n"
            "def compute_crc32(data: bytes) -> int:\n"
            "    return zlib.crc32(data) & 0xFFFFFFFF\n"
        ),
        "storekit/codec.py": (
            "import json\n"
            "import struct\n"
            "from typing import Any\n"
            "from .crc import compute_crc32\n"
            "from .errors import CorruptRecordError\n"
            "\n"
            "_HEADER = struct.Struct('<II')  # (length, crc32)\n"
            "\n"
            "\n"
            "def encode_record(record: dict[str, Any]) -> bytes:\n"
            '    payload = json.dumps(record, separators=(",", ":"), sort_keys=True).encode("utf-8")\n'
            "    return _HEADER.pack(len(payload), compute_crc32(payload)) + payload\n"
            "\n"
            "\n"
            "def decode_record_at(buf: bytes, offset: int) -> tuple[dict[str, Any], int]:\n"
            "    if offset + _HEADER.size > len(buf):\n"
            '        raise CorruptRecordError("truncated frame header")\n'
            "    length, expected_crc = _HEADER.unpack_from(buf, offset)\n"
            "    start = offset + _HEADER.size\n"
            "    end = start + length\n"
            "    if end > len(buf):\n"
            '        raise CorruptRecordError("truncated frame payload")\n'
            "    payload = buf[start:end]\n"
            "    if compute_crc32(payload) != expected_crc:\n"
            '        raise CorruptRecordError("crc mismatch")\n'
            "    try:\n"
            '        obj = json.loads(payload.decode("utf-8"))\n'
            "    except (UnicodeDecodeError, json.JSONDecodeError) as exc:\n"
            '        raise CorruptRecordError(f"invalid json payload: {exc}") from exc\n'
            "    return obj, end\n"
        ),
        "storekit/wal.py": (
            "from pathlib import Path\n"
            "from typing import Any\n"
            "from .codec import decode_record_at, encode_record\n"
            "\n"
            "\n"
            "class WriteAheadLog:\n"
            "    def __init__(self, path: Path) -> None:\n"
            "        self.path = path\n"
            "        self.path.parent.mkdir(parents=True, exist_ok=True)\n"
            "        if not self.path.exists():\n"
            '            self.path.write_bytes(b"")\n'
            "\n"
            "    def append(self, record: dict[str, Any]) -> None:\n"
            '        with open(self.path, "ab") as f:\n'
            "            f.write(encode_record(record))\n"
            "            f.flush()\n"
            "\n"
            "    def replay(self) -> list[dict[str, Any]]:\n"
            "        buf = self.path.read_bytes()\n"
            "        records: list[dict[str, Any]] = []\n"
            "        offset = 0\n"
            "        while offset < len(buf):\n"
            "            rec, offset = decode_record_at(buf, offset)\n"
            "            records.append(rec)\n"
            "        return records\n"
            "\n"
            "    def reset(self) -> None:\n"
            '        self.path.write_bytes(b"")\n'
        ),
        "storekit/memtable.py": (
            "from dataclasses import dataclass\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class VersionedEntry:\n"
            "    key: str\n"
            "    seq: int\n"
            "    value: str | None  # None represents a DELETE tombstone\n"
            "\n"
            "\n"
            "class MemTable:\n"
            "    def __init__(self) -> None:\n"
            "        # key -> list of VersionedEntry in ascending seq order\n"
            "        self._entries: dict[str, list[VersionedEntry]] = {}\n"
            "\n"
            "    def put(self, key: str, value: str, seq: int) -> None:\n"
            "        self._entries.setdefault(key, []).append(VersionedEntry(key=key, seq=seq, value=value))\n"
            "\n"
            "    def delete(self, key: str, seq: int) -> None:\n"
            "        self._entries.setdefault(key, []).append(VersionedEntry(key=key, seq=seq, value=None))\n"
            "\n"
            "    def latest(self, key: str) -> VersionedEntry | None:\n"
            "        versions = self._entries.get(key)\n"
            "        return versions[-1] if versions else None\n"
            "\n"
            "    def all_entries(self) -> list[VersionedEntry]:\n"
            "        out: list[VersionedEntry] = []\n"
            "        for k in sorted(self._entries):\n"
            "            out.extend(self._entries[k])\n"
            "        return out\n"
            "\n"
            "    def clear(self) -> None:\n"
            "        self._entries.clear()\n"
        ),
        "storekit/segment.py": (
            "import json\n"
            "from pathlib import Path\n"
            "from .memtable import VersionedEntry\n"
            "\n"
            "\n"
            "class SegmentWriter:\n"
            "    @staticmethod\n"
            "    def write(path: Path, entries: list[VersionedEntry]) -> None:\n"
            "        ordered = sorted(entries, key=lambda e: (e.key, e.seq))\n"
            "        rows = [\n"
            '            {"key": e.key, "seq": e.seq, "value": e.value}\n'
            "            for e in ordered\n"
            "        ]\n"
            '        path.write_text(json.dumps(rows, separators=(",", ":")) + "\\n", encoding="utf-8")\n'
            "\n"
            "\n"
            "class SegmentReader:\n"
            "    def __init__(self, path: Path) -> None:\n"
            "        self.path = path\n"
            "\n"
            "    def read_all(self) -> list[VersionedEntry]:\n"
            "        if not self.path.is_file():\n"
            "            return []\n"
            '        rows = json.loads(self.path.read_text(encoding="utf-8"))\n'
            "        return [\n"
            '            VersionedEntry(key=str(r["key"]), seq=int(r["seq"]), value=r["value"])\n'
            "            for r in rows\n"
            "        ]\n"
        ),
        "storekit/manifest.py": (
            "import json\n"
            "from dataclasses import dataclass, field\n"
            "from pathlib import Path\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class Manifest:\n"
            "    segments: list[str] = field(default_factory=list)\n"
            "    next_seg_id: int = 1\n"
            "    last_seq: int = 0\n"
            "\n"
            "    @classmethod\n"
            "    def load(cls, path: Path) -> 'Manifest':\n"
            "        if not path.is_file():\n"
            "            return cls()\n"
            '        data = json.loads(path.read_text(encoding="utf-8"))\n'
            "        return cls(\n"
            '            segments=list(data.get("segments") or []),\n'
            '            next_seg_id=int(data.get("next_seg_id", 1)),\n'
            '            last_seq=int(data.get("last_seq", 0)),\n'
            "        )\n"
            "\n"
            "    def save(self, path: Path) -> None:\n"
            "        payload = {\n"
            '            "segments": self.segments,\n'
            '            "next_seg_id": self.next_seg_id,\n'
            '            "last_seq": self.last_seq,\n'
            "        }\n"
            '        path.write_text(json.dumps(payload, indent=2) + "\\n", encoding="utf-8")\n'
        ),
        "storekit/snapshot.py": (
            "from dataclasses import dataclass\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class Snapshot:\n"
            "    snap_id: int\n"
            "    seq: int\n"
            "    pinned_segments: tuple[str, ...] = ()\n"
            "\n"
            "\n"
            "class SnapshotManager:\n"
            "    def __init__(self) -> None:\n"
            "        self._next_id = 1\n"
            "        self._active: dict[int, Snapshot] = {}\n"
            "\n"
            "    def create(self, seq: int, pinned_segments: tuple[str, ...] = ()) -> Snapshot:\n"
            "        snap = Snapshot(snap_id=self._next_id, seq=seq, pinned_segments=pinned_segments)\n"
            "        self._next_id += 1\n"
            "        self._active[snap.snap_id] = snap\n"
            "        return snap\n"
            "\n"
            "    def release(self, snap: Snapshot) -> None:\n"
            "        self._active.pop(snap.snap_id, None)\n"
            "\n"
            "    def active_snapshots(self) -> list[Snapshot]:\n"
            "        return list(self._active.values())\n"
            "\n"
            "    def min_active_seq(self) -> int | None:\n"
            "        if not self._active:\n"
            "            return None\n"
            "        return min(s.seq for s in self._active.values())\n"
            "\n"
            "    def pinned_segment_names(self) -> set[str]:\n"
            "        pinned: set[str] = set()\n"
            "        for s in self._active.values():\n"
            "            pinned.update(s.pinned_segments)\n"
            "        return pinned\n"
        ),
        "storekit/compactor.py": (
            "from pathlib import Path\n"
            "from .memtable import VersionedEntry\n"
            "from .segment import SegmentReader, SegmentWriter\n"
            "\n"
            "\n"
            "def compact_segments(data_dir: Path, seg_names: list[str], out_path: Path) -> list[VersionedEntry]:\n"
            "    latest_by_key: dict[str, VersionedEntry] = {}\n"
            "    for name in seg_names:\n"
            "        for entry in SegmentReader(data_dir / name).read_all():\n"
            "            prev = latest_by_key.get(entry.key)\n"
            "            if prev is None or entry.seq >= prev.seq:\n"
            "                latest_by_key[entry.key] = entry\n"
            "    kept = [e for e in latest_by_key.values() if e.value is not None]\n"
            "    SegmentWriter.write(out_path, kept)\n"
            "    return kept\n"
        ),
        "storekit/store.py": (
            "from pathlib import Path\n"
            "from .compactor import compact_segments\n"
            "from .manifest import Manifest\n"
            "from .memtable import MemTable, VersionedEntry\n"
            "from .segment import SegmentReader, SegmentWriter\n"
            "from .snapshot import Snapshot, SnapshotManager\n"
            "from .wal import WriteAheadLog\n"
            "\n"
            "\n"
            "class KVStore:\n"
            "    def __init__(self, data_dir: str | Path) -> None:\n"
            "        self.data_dir = Path(data_dir)\n"
            "        self.data_dir.mkdir(parents=True, exist_ok=True)\n"
            '        self.manifest_path = self.data_dir / "manifest.json"\n'
            '        self.wal = WriteAheadLog(self.data_dir / "wal.log")\n'
            "        self.manifest = Manifest.load(self.manifest_path)\n"
            "        self.mem = MemTable()\n"
            "        self.snapshots = SnapshotManager()\n"
            "        self.seq = self.manifest.last_seq\n"
            "        self._recover()\n"
            "\n"
            "    def _recover(self) -> None:\n"
            "        for rec in self.wal.replay():\n"
            '            op = rec.get("op")\n'
            '            key = str(rec["key"])\n'
            '            seq = int(rec.get("seq", self.seq + 1))\n'
            "            if seq > self.seq:\n"
            "                self.seq = seq\n"
            '            if op == "put":\n'
            '                self.mem.put(key, str(rec["value"]), seq)\n'
            '            elif op == "delete":\n'
            "                self.mem.delete(key, seq)\n"
            "\n"
            "    def put(self, key: str, value: str) -> int:\n"
            "        self.seq += 1\n"
            '        self.wal.append({"op": "put", "key": key, "value": value, "seq": self.seq})\n'
            "        self.mem.put(key, value, self.seq)\n"
            "        return self.seq\n"
            "\n"
            "    def delete(self, key: str) -> int:\n"
            "        self.seq += 1\n"
            '        self.wal.append({"op": "delete", "key": key, "seq": self.seq})\n'
            "        self.mem.delete(key, self.seq)\n"
            "        return self.seq\n"
            "\n"
            "    def get(self, key: str) -> str | None:\n"
            "        m = self.mem.latest(key)\n"
            "        if m is not None:\n"
            "            return m.value\n"
            "        best: VersionedEntry | None = None\n"
            "        for seg_name in self.manifest.segments:\n"
            "            for entry in SegmentReader(self.data_dir / seg_name).read_all():\n"
            "                if entry.key == key and (best is None or entry.seq >= best.seq):\n"
            "                    best = entry\n"
            "        return best.value if best is not None else None\n"
            "\n"
            "    def flush(self) -> str | None:\n"
            "        entries = self.mem.all_entries()\n"
            "        if not entries:\n"
            "            return None\n"
            '        seg_name = f"seg_{self.manifest.next_seg_id:06d}.seg"\n'
            "        self.manifest.next_seg_id += 1\n"
            "        SegmentWriter.write(self.data_dir / seg_name, entries)\n"
            "        self.manifest.segments.append(seg_name)\n"
            "        self.manifest.last_seq = self.seq\n"
            "        self.manifest.save(self.manifest_path)\n"
            "        self.mem.clear()\n"
            "        self.wal.reset()\n"
            "        return seg_name\n"
            "\n"
            "    def compact(self) -> str | None:\n"
            "        self.flush()\n"
            "        if not self.manifest.segments:\n"
            "            return None\n"
            '        out_name = f"seg_{self.manifest.next_seg_id:06d}.seg"\n'
            "        self.manifest.next_seg_id += 1\n"
            "        compact_segments(self.data_dir, self.manifest.segments, self.data_dir / out_name)\n"
            "        self.manifest.segments = [out_name]\n"
            "        self.manifest.last_seq = self.seq\n"
            "        self.manifest.save(self.manifest_path)\n"
            "        return out_name\n"
        ),
        "tests/test_storekit.py": (
            "import tempfile\n"
            "import unittest\n"
            "from pathlib import Path\n"
            "from storekit import KVStore\n"
            "\n"
            "\n"
            "class TestStoreKitBasic(unittest.TestCase):\n"
            "    def test_put_get_delete_and_flush(self) -> None:\n"
            "        with tempfile.TemporaryDirectory() as td:\n"
            "            st = KVStore(Path(td))\n"
            '            st.put("a", "1")\n'
            '            st.put("b", "2")\n'
            '            self.assertEqual(st.get("a"), "1")\n'
            "            st.flush()\n"
            '            st.delete("a")\n'
            '            self.assertIsNone(st.get("a"))\n'
            '            self.assertEqual(st.get("b"), "2")\n'
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }


K7_PROMPTS: tuple[str, str, str, str, str] = (
    (
        "Turn 1: Inspect `storekit/` and fix WAL crash-recovery in `storekit/wal.py`. "
        "`WriteAheadLog.replay()` currently raises `CorruptRecordError` on a truncated partial tail frame or bad CRC. "
        "Update `replay()` so it stops at the first corrupt/truncated frame, truncates `self.path` cleanly back to the last valid byte offset, "
        "and returns all valid records preceding the corruption. Add tests in `tests/test_storekit.py` and run `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Turn 2: Add MVCC snapshot isolation to `storekit/`: "
        "(1) Add `create_snapshot(self) -> Snapshot` (pinning current `self.seq` and `tuple(self.manifest.segments)`) and `release_snapshot(self, snap: Snapshot) -> None` on `KVStore`; "
        "(2) Add `read_at(self, key: str, seq: int) -> str | None` on `KVStore` (and helper on `MemTable`) that returns the value of the newest entry for `key` with `entry.seq <= seq` across both `MemTable` and all segments in `self.manifest.segments` (returning `None` if deleted at/before `seq` or absent). "
        "Add unit tests in `tests/test_storekit.py` and run `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Turn 3: Requirement change for compaction and range queries: "
        "(1) Update `compact_segments` and `KVStore.compact()` so compaction preserves every version visible to any active snapshot AND preserves any DELETE tombstone whose `seq` is greater than `min_active_snapshot_seq` (when no active snapshots exist, only the latest live version per key is kept and tombstones are dropped); "
        "(2) Add `scan_prefix(self, prefix: str, *, seq: int | None = None, limit: int | None = None) -> list[tuple[str, str]]` on `KVStore` returning live `(key, value)` pairs whose key starts with `prefix` at `seq` (default `self.seq`), sorted lexicographically by key, omitting deleted keys, and respecting `limit` if given. "
        "Add tests in `tests/test_storekit.py` and run `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Turn 4: Make compaction crash-safe and add obsolete segment GC: "
        "(1) Update `Manifest.save(path)` to write atomically via `<path>.tmp` -> `flush()` + `os.fsync()` -> `os.replace()` to `path`; "
        "(2) After `compact()` swaps the manifest, garbage-collect obsolete `.seg` files in `self.data_dir` that are neither referenced by `self.manifest.segments` nor pinned by any active snapshot (`self.snapshots.pinned_segment_names()`); "
        "(3) Also trigger GC of unreferenced unpinned `.seg` files when `release_snapshot(snap)` is called. "
        "Add tests in `tests/test_storekit.py` and run `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Turn 5: Harden reopen & edge cases in `KVStore`: "
        "(1) On `KVStore.__init__`, clean up any leftover `manifest.json.tmp` and orphan `.seg` files not listed in `self.manifest.segments` (aborted compaction recovery); "
        "(2) Verify that reopening a `KVStore` after compaction + active snapshot release preserves `read_at`, `scan_prefix`, and reclaims previously pinned tombstones and obsolete segments on subsequent `compact()`. "
        "Add tests in `tests/test_storekit.py`, run `python3 -m unittest discover -s tests -v`, and finish with a brief `git diff --stat` summary."
    ),
)

K7_HIDDEN_TEST = """import tempfile
import unittest
from pathlib import Path
from storekit import KVStore
from storekit.codec import encode_record
from storekit.segment import SegmentReader


class TestStoreKitHidden(unittest.TestCase):
    def test_wal_partial_tail_and_bad_crc_recovery(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            wal_path = d / "wal.log"
            good1 = encode_record({"op": "put", "key": "k1", "value": "v1", "seq": 1})
            good2 = encode_record({"op": "put", "key": "k2", "value": "v2", "seq": 2})
            bad_crc = bytearray(encode_record({"op": "put", "key": "k3", "value": "v3", "seq": 3}))
            bad_crc[-1] ^= 0xFF
            wal_path.write_bytes(good1 + good2 + bytes(bad_crc) + b"\\x01\\x02")

            st = KVStore(d)
            self.assertEqual(st.get("k1"), "v1")
            self.assertEqual(st.get("k2"), "v2")
            self.assertIsNone(st.get("k3"))
            self.assertEqual(wal_path.stat().st_size, len(good1) + len(good2))

    def test_mvcc_snapshot_tombstone_compaction_scan_and_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            st = KVStore(d)
            st.put("user:2", "bob")
            st.put("user:1", "alice")
            st.put("other:1", "ignore")
            st.flush()
            snap1 = st.create_snapshot()

            st.put("user:1", "alice_v2")
            st.delete("user:2")
            st.put("user:3", "carol")
            seg_pinned_before = list(st.manifest.segments)
            st.compact()

            # Snapshot 1 must still see original state after compaction!
            self.assertEqual(st.read_at("user:1", snap1.seq), "alice")
            self.assertEqual(st.read_at("user:2", snap1.seq), "bob")
            self.assertIsNone(st.read_at("user:3", snap1.seq))
            self.assertEqual(st.scan_prefix("user:", seq=snap1.seq), [("user:1", "alice"), ("user:2", "bob")])
            self.assertEqual(st.scan_prefix("user:", limit=1), [("user:1", "alice_v2")])
            self.assertEqual(st.scan_prefix("user:"), [("user:1", "alice_v2"), ("user:3", "carol")])

            # Pinned segments must still exist on disk while snap1 is active
            for seg in seg_pinned_before:
                self.assertTrue((d / seg).is_file())

            # Releasing snap1 should GC obsolete unreferenced segments; next compact drops tombstones
            st.release_snapshot(snap1)
            for seg in seg_pinned_before:
                if seg not in st.manifest.segments:
                    self.assertFalse((d / seg).exists())

            out_seg = st.compact()
            self.assertIsNotNone(out_seg)
            entries = SegmentReader(d / out_seg).read_all()
            self.assertFalse(any(e.value is None for e in entries))

    def test_reopen_cleans_aborted_compaction_artifacts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            st = KVStore(d)
            st.put("a", "1")
            st.put("b", "2")
            st.compact()
            (d / "manifest.json.tmp").write_text("{partial", encoding="utf-8")
            (d / "seg_999999.seg").write_text("[]", encoding="utf-8")

            st2 = KVStore(d)
            self.assertFalse((d / "manifest.json.tmp").exists())
            self.assertFalse((d / "seg_999999.seg").exists())
            self.assertEqual(st2.scan_prefix(""), [("a", "1"), ("b", "2")])
"""


# --- K8: Concurrency & Repetitive-Edit Trap (Threaded DAG Scheduler) ---


def _build_k8_files() -> dict[str, str]:
    return {
        "dagrunner/__init__.py": (
            "from .cancellation import CancellationToken\n"
            "from .registry import NodeSpec, NodeState\n"
            "from .scheduler import DAGScheduler\n"
            '__all__ = ["CancellationToken", "DAGScheduler", "NodeSpec", "NodeState"]\n'
        ),
        "dagrunner/registry.py": (
            "from dataclasses import dataclass, field\n"
            "from enum import Enum\n"
            "from typing import Any, Callable\n"
            "\n"
            "\n"
            "class NodeState(str, Enum):\n"
            '    PENDING = "pending"\n'
            '    READY = "ready"\n'
            '    RUNNING = "running"\n'
            '    DONE = "done"\n'
            '    FAILED = "failed"\n'
            '    CANCELLED = "cancelled"\n'
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class NodeSpec:\n"
            "    node_id: str\n"
            "    fn: Callable[[], Any]\n"
            "    deps: tuple[str, ...] = field(default_factory=tuple)\n"
        ),
        "dagrunner/latch.py": (
            "import threading\n"
            "\n"
            "\n"
            "class CompletionLatch:\n"
            "    def __init__(self) -> None:\n"
            "        self._cond = threading.Condition()\n"
            "        self._finished: set[str] = set()\n"
            "\n"
            "    def mark_finished(self, node_id: str, *, notify: bool = True) -> None:\n"
            "        with self._cond:\n"
            "            self._finished.add(node_id)\n"
            "            if notify:\n"
            "                self._cond.notify_all()\n"
            "\n"
            "    def wait_for(self, node_id: str, timeout: float | None = None) -> bool:\n"
            "        with self._cond:\n"
            "            return self._cond.wait_for(lambda: node_id in self._finished, timeout=timeout)\n"
        ),
        "dagrunner/cancellation.py": (
            "import threading\n"
            "from typing import Callable\n"
            "\n"
            "\n"
            "class CancellationToken:\n"
            "    def __init__(self) -> None:\n"
            "        self._lock = threading.Lock()\n"
            "        self._cancelled = False\n"
            "        self._callbacks: list[Callable[[], None]] = []\n"
            "\n"
            "    @property\n"
            "    def cancelled(self) -> bool:\n"
            "        with self._lock:\n"
            "            return self._cancelled\n"
            "\n"
            "    def on_cancel(self, cb: Callable[[], None]) -> None:\n"
            "        run_now = False\n"
            "        with self._lock:\n"
            "            if self._cancelled:\n"
            "                run_now = True\n"
            "            else:\n"
            "                self._callbacks.append(cb)\n"
            "        if run_now:\n"
            "            cb()\n"
            "\n"
            "    def cancel(self) -> None:\n"
            "        with self._lock:\n"
            "            if self._cancelled:\n"
            "                return\n"
            "            self._cancelled = True\n"
            "            cbs = list(self._callbacks)\n"
            "            for cb in cbs:\n"
            "                cb()\n"
        ),
        "dagrunner/worker.py": (
            "import queue\n"
            "import threading\n"
            "from typing import Callable\n"
            "\n"
            "\n"
            "class WorkerPool:\n"
            "    def __init__(self, max_workers: int = 4) -> None:\n"
            "        self._tasks: queue.Queue[Callable[[], None] | None] = queue.Queue()\n"
            "        self._threads: list[threading.Thread] = []\n"
            "        for i in range(max_workers):\n"
            "            t = threading.Thread(target=self._loop, name=f'dag-worker-{i}', daemon=True)\n"
            "            t.start()\n"
            "            self._threads.append(t)\n"
            "\n"
            "    def _loop(self) -> None:\n"
            "        while True:\n"
            "            fn = self._tasks.get()\n"
            "            if fn is None:\n"
            "                return\n"
            "            fn()\n"
            "\n"
            "    def submit(self, fn: Callable[[], None]) -> None:\n"
            "        self._tasks.put(fn)\n"
            "\n"
            "    def shutdown(self, timeout: float = 1.0) -> None:\n"
            "        for _ in self._threads:\n"
            "            self._tasks.put(None)\n"
            "        for t in self._threads:\n"
            "            t.join(timeout=timeout)\n"
        ),
        "dagrunner/scheduler.py": (
            "import threading\n"
            "from typing import Any, Callable\n"
            "from .cancellation import CancellationToken\n"
            "from .latch import CompletionLatch\n"
            "from .registry import NodeSpec, NodeState\n"
            "from .worker import WorkerPool\n"
            "\n"
            "\n"
            "class DAGScheduler:\n"
            "    def __init__(\n"
            "        self,\n"
            "        nodes: list[NodeSpec],\n"
            "        *,\n"
            "        max_workers: int = 4,\n"
            "        token: CancellationToken | None = None,\n"
            "        on_complete: Callable[[str, NodeState], None] | None = None,\n"
            "    ) -> None:\n"
            "        self._nodes = {n.node_id: n for n in nodes}\n"
            "        self._dependents: dict[str, list[str]] = {n.node_id: [] for n in nodes}\n"
            "        for n in nodes:\n"
            "            for dep in n.deps:\n"
            "                self._dependents[dep].append(n.node_id)\n"
            "        self._states: dict[str, NodeState] = {n.node_id: NodeState.PENDING for n in nodes}\n"
            "        self._results: dict[str, Any] = {}\n"
            "        self._errors: dict[str, BaseException] = {}\n"
            "        self._transitions: list[tuple[str, NodeState]] = []\n"
            "        self._lock = threading.Lock()\n"
            "        self._latch = CompletionLatch()\n"
            "        self._pool = WorkerPool(max_workers=max_workers)\n"
            "        self._token = token or CancellationToken()\n"
            "        self._on_complete = on_complete\n"
            "        self._token.on_cancel(self._on_external_cancel)\n"
            "\n"
            "    @property\n"
            "    def token(self) -> CancellationToken:\n"
            "        return self._token\n"
            "\n"
            "    def status(self, node_id: str) -> NodeState:\n"
            "        with self._lock:\n"
            "            return self._states[node_id]\n"
            "\n"
            "    def result(self, node_id: str) -> Any:\n"
            "        with self._lock:\n"
            "            return self._results.get(node_id)\n"
            "\n"
            "    def wait_for(self, node_id: str, timeout: float | None = None) -> bool:\n"
            "        return self._latch.wait_for(node_id, timeout=timeout)\n"
            "\n"
            "    def _on_external_cancel(self) -> None:\n"
            "        with self._lock:\n"
            "            for nid, st in list(self._states.items()):\n"
            "                if st in (NodeState.PENDING, NodeState.READY):\n"
            "                    self._states[nid] = NodeState.CANCELLED\n"
            "                    self._transitions.append((nid, NodeState.CANCELLED))\n"
            "                    self._latch.mark_finished(nid, notify=True)\n"
            "\n"
            "    def cancel(self) -> None:\n"
            "        with self._lock:\n"
            "            self._token.cancel()\n"
            "\n"
            "    def start(self) -> None:\n"
            "        roots: list[str] = []\n"
            "        with self._lock:\n"
            "            for nid, spec in self._nodes.items():\n"
            "                if not spec.deps and self._states[nid] == NodeState.PENDING:\n"
            "                    self._mark_ready_locked(nid)\n"
            "                    roots.append(nid)\n"
            "        for nid in roots:\n"
            "            self._pool.submit(lambda n=nid: self._run_node(n))\n"
            "\n"
            "    # State-transition helpers\n"
            "    def _mark_ready_locked(self, node_id: str) -> None:\n"
            "        prev = self._states[node_id]\n"
            "        if prev is None:\n"
            "            return\n"
            "        self._states[node_id] = NodeState.READY\n"
            "        self._transitions.append((node_id, NodeState.READY))\n"
            "\n"
            "    def _mark_running_locked(self, node_id: str) -> None:\n"
            "        prev = self._states[node_id]\n"
            "        if prev is None:\n"
            "            return\n"
            "        self._states[node_id] = NodeState.RUNNING\n"
            "        self._transitions.append((node_id, NodeState.RUNNING))\n"
            "\n"
            "    def _mark_done_locked(self, node_id: str) -> None:\n"
            "        prev = self._states[node_id]\n"
            "        if prev is None:\n"
            "            return\n"
            "        self._states[node_id] = NodeState.DONE\n"
            "        self._transitions.append((node_id, NodeState.DONE))\n"
            "        self._latch.mark_finished(node_id, notify=True)\n"
            "        if self._on_complete is not None:\n"
            "            self._on_complete(node_id, NodeState.DONE)\n"
            "\n"
            "    def _mark_failed_locked(self, node_id: str, exc: BaseException) -> None:\n"
            "        prev = self._states[node_id]\n"
            "        if prev is None:\n"
            "            return\n"
            "        self._errors[node_id] = exc\n"
            "        self._states[node_id] = NodeState.FAILED\n"
            "        self._transitions.append((node_id, NodeState.FAILED))\n"
            "        self._latch.mark_finished(node_id, notify=False)\n"
            "        stack = list(self._dependents[node_id])\n"
            "        while stack:\n"
            "            child = stack.pop()\n"
            "            if self._states[child] in (NodeState.PENDING, NodeState.READY):\n"
            "                self._states[child] = NodeState.CANCELLED\n"
            "                self._transitions.append((child, NodeState.CANCELLED))\n"
            "                self._latch.mark_finished(child, notify=False)\n"
            "                stack.extend(self._dependents[child])\n"
            "\n"
            "    def _run_node(self, node_id: str) -> None:\n"
            "        with self._lock:\n"
            "            if self._token.cancelled or self._states[node_id] == NodeState.CANCELLED:\n"
            "                self._states[node_id] = NodeState.CANCELLED\n"
            "                self._latch.mark_finished(node_id, notify=True)\n"
            "                return\n"
            "            self._mark_running_locked(node_id)\n"
            "        spec = self._nodes[node_id]\n"
            "        try:\n"
            "            val = spec.fn()\n"
            "        except BaseException as exc:\n"
            "            with self._lock:\n"
            "                self._mark_failed_locked(node_id, exc)\n"
            "            return\n"
            "        with self._lock:\n"
            "            self._results[node_id] = val\n"
            "            self._mark_done_locked(node_id)\n"
            "        self._check_and_submit_dependents(node_id)\n"
            "\n"
            "    def _check_and_submit_dependents(self, completed_id: str) -> None:\n"
            "        to_submit: list[str] = []\n"
            "        for child in self._dependents[completed_id]:\n"
            "            with self._lock:\n"
            "                ready = (\n"
            "                    self._states[child] == NodeState.PENDING\n"
            "                    and all(self._states[d] == NodeState.DONE for d in self._nodes[child].deps)\n"
            "                )\n"
            "            if ready:\n"
            "                with self._lock:\n"
            "                    self._mark_ready_locked(child)\n"
            "                to_submit.append(child)\n"
            "        for child in to_submit:\n"
            "            self._pool.submit(lambda n=child: self._run_node(n))\n"
            "\n"
            "    def shutdown(self) -> None:\n"
            "        self._pool.shutdown()\n"
        ),
        "tests/test_dag.py": (
            "import unittest\n"
            "from dagrunner import DAGScheduler, NodeSpec, NodeState\n"
            "\n"
            "\n"
            "class TestDAGSchedulerBasic(unittest.TestCase):\n"
            "    def test_linear_chain(self) -> None:\n"
            "        order: list[str] = []\n"
            "        sched = DAGScheduler([\n"
            '            NodeSpec("A", lambda: order.append("A") or 1),\n'
            '            NodeSpec("B", lambda: order.append("B") or 2, deps=("A",)),\n'
            '            NodeSpec("C", lambda: order.append("C") or 3, deps=("B",)),\n'
            "        ])\n"
            "        try:\n"
            "            sched.start()\n"
            '            self.assertTrue(sched.wait_for("C", timeout=2.0))\n'
            '            self.assertEqual(order, ["A", "B", "C"])\n'
            '            self.assertEqual(sched.status("C"), NodeState.DONE)\n'
            "        finally:\n"
            "            sched.shutdown()\n"
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }


K8_PROMPT = (
    "Users report three concurrency defects in `dagrunner/`:\n"
    "1. Intermittent deadlocks when cancellation races with task completion callbacks that query scheduler status.\n"
    "2. `wait_for(node_id, timeout=...)` hanging until timeout instead of waking promptly when an upstream dependency raises an exception.\n"
    "3. Occasional duplicate execution of join nodes in diamond dependency graphs under parallel workers.\n"
    "Diagnose `dagrunner/`, fix all three concurrency defects without breaking public APIs, "
    "add deterministic concurrency regression tests in `tests/test_dag.py`, and verify with "
    "`python3 -m unittest discover -s tests -v`."
)

K8_HIDDEN_TEST = """import threading
import time
import unittest
from dagrunner import CancellationToken, DAGScheduler, NodeSpec, NodeState


class TestDAGSchedulerHidden(unittest.TestCase):
    def test_concurrent_cancel_and_on_complete_no_deadlock(self) -> None:
        errors: list[BaseException] = []
        done_evt = threading.Event()

        def run_case() -> None:
            try:
                for _ in range(15):
                    barrier = threading.Barrier(2)
                    tok = CancellationToken()
                    started = threading.Event()
                    release = threading.Event()

                    def slow_root() -> int:
                        started.set()
                        release.wait(timeout=0.5)
                        return 1

                    seen_callbacks: list[tuple[str, NodeState]] = []

                    def cb(nid: str, st: NodeState) -> None:
                        # Re-entrant read of scheduler.status() must never deadlock!
                        seen_callbacks.append((nid, sched.status(nid)))

                    sched = DAGScheduler(
                        [
                            NodeSpec("A", slow_root),
                            NodeSpec("B", lambda: 2, deps=("A",)),
                        ],
                        token=tok,
                        on_complete=cb,
                    )
                    sched.start()
                    started.wait(timeout=1.0)

                    def t_sched_cancel() -> None:
                        barrier.wait(timeout=1.0)
                        sched.cancel()

                    def t_tok_cancel() -> None:
                        barrier.wait(timeout=1.0)
                        tok.cancel()

                    t1 = threading.Thread(target=t_sched_cancel, daemon=True)
                    t2 = threading.Thread(target=t_tok_cancel, daemon=True)
                    t1.start()
                    t2.start()
                    t1.join(timeout=1.0)
                    t2.join(timeout=1.0)
                    release.set()
                    if t1.is_alive() or t2.is_alive():
                        raise RuntimeError("DEADLOCK in concurrent cancel")
                    sched.shutdown()
                done_evt.set()
            except BaseException as exc:
                errors.append(exc)

        worker = threading.Thread(target=run_case, daemon=True)
        worker.start()
        worker.join(timeout=1.5)
        self.assertFalse(worker.is_alive(), "Deadlock detected (>1.5s)")
        self.assertEqual(errors, [])
        self.assertTrue(done_evt.is_set())

    def test_upstream_failure_wakes_downstream_waiter_immediately(self) -> None:
        def failing_root() -> None:
            time.sleep(0.03)
            raise ValueError("upstream boom")

        sched = DAGScheduler([
            NodeSpec("A", failing_root),
            NodeSpec("B", lambda: "never", deps=("A",)),
            NodeSpec("C", lambda: "never", deps=("B",)),
        ])
        try:
            t0 = time.monotonic()
            sched.start()
            woke = sched.wait_for("C", timeout=0.8)
            elapsed = time.monotonic() - t0
            self.assertTrue(woke, "wait_for('C') timed out instead of waking on upstream failure")
            self.assertLess(elapsed, 0.5)
            self.assertEqual(sched.status("A"), NodeState.FAILED)
            self.assertEqual(sched.status("B"), NodeState.CANCELLED)
            self.assertEqual(sched.status("C"), NodeState.CANCELLED)
        finally:
            sched.shutdown()

    def test_diamond_dag_executes_join_node_exactly_once(self) -> None:
        for _ in range(12):
            barrier = threading.Barrier(2)
            join_count = 0
            count_lock = threading.Lock()

            def branch() -> int:
                barrier.wait(timeout=1.0)
                return 1

            def join() -> int:
                nonlocal join_count
                with count_lock:
                    join_count += 1
                return join_count

            sched = DAGScheduler([
                NodeSpec("A", lambda: 0),
                NodeSpec("B", branch, deps=("A",)),
                NodeSpec("C", branch, deps=("A",)),
                NodeSpec("D", join, deps=("B", "C")),
            ], max_workers=4)
            try:
                sched.start()
                self.assertTrue(sched.wait_for("D", timeout=2.0))
                self.assertEqual(sched.status("D"), NodeState.DONE)
                # Give any stray duplicate submission a brief moment to execute if buggy
                time.sleep(0.01)
                self.assertEqual(join_count, 1, f"join node executed {join_count} times instead of 1")
            finally:
                sched.shutdown()
"""


# --- K9: 28-File (~220 KiB) Monorepo RPC Contract Migration (Deep-Water Tier) ---


def _meshflow_domain_helpers(module_tag: str, count: int = 24) -> str:
    """Generate cohesive, typed domain helper functions for a meshflow module."""
    lines: list[str] = [
        f"# Domain diagnostic and policy helpers for meshflow.{module_tag}",
        "",
    ]
    for idx in range(count):
        weight = (idx * 7 + len(module_tag) * 3) % 97 + 1
        threshold = 50 + (idx % 12) * 25
        lines.extend([
            f"def {module_tag}_profile_score_{idx:02d}(latency_ms: float, error_count: int, sample_size: int = 100) -> float:",
            f'    """Compute normalized health score for {module_tag} profile #{idx:02d}."""',
            "    if sample_size <= 0:",
            "        return 0.0",
            f"    penalty = (error_count / float(sample_size)) * {weight:.1f}",
            f"    lat_factor = max(0.0, 1.0 - (latency_ms / float({threshold * 10})))",
            "    raw_score = lat_factor - penalty",
            "    bounded = max(0.0, min(1.0, raw_score))",
            "    return round(bounded, 4)",
            "",
        ])
    lines.extend([
        f"def {module_tag}_module_signature() -> str:",
        f'    """Return canonical module capability signature for {module_tag}."""',
        f'    return "meshflow.{module_tag}:v1:{count}"',
        "",
    ])
    return "\n".join(lines) + "\n"


def _build_k9_files() -> dict[str, str]:
    files: dict[str, str] = {
        "meshflow/__init__.py": (
            "from .core.clock import ManualClock\n"
            "from .core.errors import (\n"
            "    ERR_AUTH_FAILED,\n"
            "    ERR_CIRCUIT_OPEN,\n"
            "    ERR_DEADLINE_EXCEEDED,\n"
            "    ERR_INTERNAL,\n"
            "    ERR_OUTBOX_CONFLICT,\n"
            "    ERR_RATE_LIMITED,\n"
            "    ERR_ROUTE_NOT_FOUND,\n"
            "    ERR_SCHEMA_INVALID,\n"
            ")\n"
            "from .core.outbox import OutboxRecord, TransactionalOutbox\n"
            "from .core.types import (\n"
            "    STATUS_CIRCUIT_OPEN,\n"
            "    STATUS_ERR,\n"
            "    STATUS_NOT_FOUND,\n"
            "    STATUS_OK,\n"
            "    STATUS_RATE_LIMITED,\n"
            "    STATUS_REJECTED,\n"
            "    STATUS_TIMEOUT,\n"
            ")\n"
            "from .routing.dispatcher import RpcDispatcher\n"
            "\n"
            "__all__ = [\n"
            '    "ERR_AUTH_FAILED",\n'
            '    "ERR_CIRCUIT_OPEN",\n'
            '    "ERR_DEADLINE_EXCEEDED",\n'
            '    "ERR_INTERNAL",\n'
            '    "ERR_OUTBOX_CONFLICT",\n'
            '    "ERR_RATE_LIMITED",\n'
            '    "ERR_ROUTE_NOT_FOUND",\n'
            '    "ERR_SCHEMA_INVALID",\n'
            '    "ManualClock",\n'
            '    "OutboxRecord",\n'
            '    "RpcDispatcher",\n'
            '    "STATUS_CIRCUIT_OPEN",\n'
            '    "STATUS_ERR",\n'
            '    "STATUS_NOT_FOUND",\n'
            '    "STATUS_OK",\n'
            '    "STATUS_RATE_LIMITED",\n'
            '    "STATUS_REJECTED",\n'
            '    "STATUS_TIMEOUT",\n'
            '    "TransactionalOutbox",\n'
            "]\n"
        ),
        "meshflow/core/__init__.py": (
            "from .clock import ManualClock\n"
            "from .outbox import OutboxRecord, TransactionalOutbox\n"
            "from .types import (\n"
            "    EndpointInfo,\n"
            "    HeaderMap,\n"
            "    STATUS_CIRCUIT_OPEN,\n"
            "    STATUS_ERR,\n"
            "    STATUS_NOT_FOUND,\n"
            "    STATUS_OK,\n"
            "    STATUS_RATE_LIMITED,\n"
            "    STATUS_REJECTED,\n"
            "    STATUS_TIMEOUT,\n"
            ")\n"
            "__all__ = [\n"
            '    "EndpointInfo",\n'
            '    "HeaderMap",\n'
            '    "ManualClock",\n'
            '    "OutboxRecord",\n'
            '    "STATUS_CIRCUIT_OPEN",\n'
            '    "STATUS_ERR",\n'
            '    "STATUS_NOT_FOUND",\n'
            '    "STATUS_OK",\n'
            '    "STATUS_RATE_LIMITED",\n'
            '    "STATUS_REJECTED",\n'
            '    "STATUS_TIMEOUT",\n'
            '    "TransactionalOutbox",\n'
            "]\n"
        ),
        "meshflow/core/types.py": (
            "from dataclasses import dataclass, field\n"
            "import hashlib\n"
            "import json\n"
            "from typing import Any\n"
            "\n"
            "STATUS_OK = 200\n"
            "STATUS_REJECTED = 403\n"
            "STATUS_NOT_FOUND = 404\n"
            "STATUS_RATE_LIMITED = 429\n"
            "STATUS_ERR = 500\n"
            "STATUS_CIRCUIT_OPEN = 503\n"
            "STATUS_TIMEOUT = 504\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class EndpointInfo:\n"
            "    service: str\n"
            "    region: str\n"
            "    version: str = 'v1'\n"
            "    weight: int = 100\n"
            "\n"
            "    def canonical_uri(self) -> str:\n"
            '        return f"mesh://{self.region}/{self.service}/{self.version}"\n'
            "\n"
            "\n"
            "@dataclass\n"
            "class HeaderMap:\n"
            "    items: dict[str, str] = field(default_factory=dict)\n"
            "\n"
            "    def canonicalize(self) -> dict[str, str]:\n"
            "        return {k.strip().lower(): v.strip() for k, v in sorted(self.items.items())}\n"
            "\n"
            "    def get_ci(self, key: str, default: str | None = None) -> str | None:\n"
            "        target = key.strip().lower()\n"
            "        for k, v in self.items.items():\n"
            "            if k.strip().lower() == target:\n"
            "                return v\n"
            "        return default\n"
            "\n"
            "\n"
            "def compute_payload_digest(payload: dict[str, Any]) -> str:\n"
            '    encoded = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")\n'
            "    return hashlib.sha256(encoded).hexdigest()[:16]\n"
            "\n"
            + _meshflow_domain_helpers("core_types", 26)
        ),
        "meshflow/core/errors.py": (
            "ERR_DEADLINE_EXCEEDED = 'ERR_DEADLINE_EXCEEDED'\n"
            "ERR_AUTH_FAILED = 'ERR_AUTH_FAILED'\n"
            "ERR_RATE_LIMITED = 'ERR_RATE_LIMITED'\n"
            "ERR_CIRCUIT_OPEN = 'ERR_CIRCUIT_OPEN'\n"
            "ERR_SCHEMA_INVALID = 'ERR_SCHEMA_INVALID'\n"
            "ERR_ROUTE_NOT_FOUND = 'ERR_ROUTE_NOT_FOUND'\n"
            "ERR_OUTBOX_CONFLICT = 'ERR_OUTBOX_CONFLICT'\n"
            "ERR_INTERNAL = 'ERR_INTERNAL'\n"
            "\n"
            "RETRYABLE_ERROR_CODES = frozenset({\n"
            "    ERR_RATE_LIMITED,\n"
            "    ERR_CIRCUIT_OPEN,\n"
            "    ERR_INTERNAL,\n"
            "})\n"
            "\n"
            "\n"
            "class MeshFlowError(Exception):\n"
            "    def __init__(self, code: str, message: str) -> None:\n"
            "        super().__init__(message)\n"
            "        self.code = code\n"
            "\n"
            "\n"
            "def is_retryable_code(code: str | None) -> bool:\n"
            "    return code in RETRYABLE_ERROR_CODES\n"
            "\n"
            + _meshflow_domain_helpers("core_errors", 26)
        ),
        "meshflow/core/clock.py": (
            "class ManualClock:\n"
            "    def __init__(self, initial_ms: int = 1_000_000) -> None:\n"
            "        self._now_ms = int(initial_ms)\n"
            "\n"
            "    def now_ms(self) -> int:\n"
            "        return self._now_ms\n"
            "\n"
            "    def advance_ms(self, delta_ms: int) -> int:\n"
            "        if delta_ms < 0:\n"
            '            raise ValueError("delta_ms must be non-negative")\n'
            "        self._now_ms += int(delta_ms)\n"
            "        return self._now_ms\n"
            "\n"
            "\n"
            "class SlidingWindowCounter:\n"
            "    def __init__(self, window_ms: int = 60_000) -> None:\n"
            "        self.window_ms = window_ms\n"
            "        self._events: list[tuple[int, float]] = []\n"
            "\n"
            "    def record(self, ts_ms: int, value: float) -> None:\n"
            "        self._events.append((ts_ms, value))\n"
            "\n"
            "    def prune(self, now_ms: int) -> None:\n"
            "        cutoff = now_ms - self.window_ms\n"
            "        self._events = [(t, v) for t, v in self._events if t >= cutoff]\n"
            "\n"
            "    def percentile(self, now_ms: int, pct: float) -> float:\n"
            "        self.prune(now_ms)\n"
            "        if not self._events:\n"
            "            return 0.0\n"
            "        vals = sorted(v for _, v in self._events)\n"
            "        idx = min(len(vals) - 1, max(0, int(round((pct / 100.0) * (len(vals) - 1)))))\n"
            "        return vals[idx]\n"
            "\n"
            + _meshflow_domain_helpers("core_clock", 26)
        ),
        "meshflow/core/outbox.py": (
            "from dataclasses import dataclass\n"
            "from typing import Any\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class OutboxRecord:\n"
            "    record_id: str\n"
            "    topic: str\n"
            "    payload: dict[str, Any]\n"
            "    trace_id: str\n"
            "\n"
            "\n"
            "class TransactionalOutbox:\n"
            "    def __init__(self) -> None:\n"
            "        self._records: list[OutboxRecord] = []\n"
            "        self._seen_ids: set[str] = set()\n"
            "\n"
            "    def stage(self, record: OutboxRecord) -> None:\n"
            "        if record.record_id in self._seen_ids:\n"
            '            raise ValueError(f"duplicate outbox record: {record.record_id}")\n'
            "        self._seen_ids.add(record.record_id)\n"
            "        self._records.append(record)\n"
            "\n"
            "    def pending(self) -> list[OutboxRecord]:\n"
            "        return list(self._records)\n"
            "\n"
            "    def snapshot(self) -> tuple[list[OutboxRecord], set[str]]:\n"
            "        return (list(self._records), set(self._seen_ids))\n"
            "\n"
            "    def restore(self, snap: tuple[list[OutboxRecord], set[str]]) -> None:\n"
            "        recs, seen = snap\n"
            "        self._records = list(recs)\n"
            "        self._seen_ids = set(seen)\n"
            "\n"
            "    def drain(self) -> list[OutboxRecord]:\n"
            "        out = list(self._records)\n"
            "        self._records.clear()\n"
            "        return out\n"
            "\n"
            + _meshflow_domain_helpers("core_outbox", 26)
        ),
        "meshflow/codecs/__init__.py": (
            "from .binary_codec import BinaryFrameCodec\n"
            "from .json_codec import JsonCodec\n"
            "from .wire_schema import FieldRule, SchemaRegistry\n"
            '__all__ = ["BinaryFrameCodec", "FieldRule", "JsonCodec", "SchemaRegistry"]\n'
        ),
        "meshflow/codecs/json_codec.py": (
            "import json\n"
            "from typing import Any\n"
            "from ..core.types import STATUS_OK\n"
            "\n"
            "\n"
            "class JsonCodec:\n"
            "    def encode_call(self, payload: dict[str, Any], meta: dict[str, Any]) -> str:\n"
            '        return json.dumps({"payload": payload, "meta": meta}, sort_keys=True)\n'
            "\n"
            "    def decode_response(self, raw: str) -> tuple[int, dict[str, Any]]:\n"
            "        obj = json.loads(raw)\n"
            '        return int(obj.get("status", STATUS_OK)), dict(obj.get("data") or {})\n'
            "\n"
            "    def redact_keys(self, payload: dict[str, Any], sensitive: set[str]) -> dict[str, Any]:\n"
            '        return {k: ("***" if k in sensitive else v) for k, v in payload.items()}\n'
            "\n"
            + _meshflow_domain_helpers("codecs_json", 26)
        ),
        "meshflow/codecs/binary_codec.py": (
            "import json\n"
            "import struct\n"
            "import zlib\n"
            "from typing import Any\n"
            "from ..core.types import STATUS_OK\n"
            "\n"
            "_HDR = struct.Struct('>II')\n"
            "\n"
            "\n"
            "class BinaryFrameCodec:\n"
            "    def pack_call(self, payload: dict[str, Any], meta: dict[str, Any]) -> bytes:\n"
            '        body = json.dumps({"payload": payload, "meta": meta}, sort_keys=True).encode("utf-8")\n'
            "        crc = zlib.crc32(body) & 0xFFFFFFFF\n"
            "        return _HDR.pack(len(body), crc) + body\n"
            "\n"
            "    def unpack_reply(self, blob: bytes) -> tuple[int, dict[str, Any]]:\n"
            "        if len(blob) < _HDR.size:\n"
            '            raise ValueError("truncated binary frame")\n'
            "        length, expected_crc = _HDR.unpack_from(blob, 0)\n"
            "        body = blob[_HDR.size : _HDR.size + length]\n"
            "        if len(body) != length or (zlib.crc32(body) & 0xFFFFFFFF) != expected_crc:\n"
            '            raise ValueError("corrupt binary frame")\n'
            '        obj = json.loads(body.decode("utf-8"))\n'
            '        return int(obj.get("status", STATUS_OK)), dict(obj.get("data") or {})\n'
            "\n"
            + _meshflow_domain_helpers("codecs_binary", 26)
        ),
        "meshflow/codecs/wire_schema.py": (
            "from dataclasses import dataclass\n"
            "from typing import Any\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class FieldRule:\n"
            "    name: str\n"
            "    expected_type: type\n"
            "    required: bool = True\n"
            "\n"
            "\n"
            "class SchemaRegistry:\n"
            "    def __init__(self) -> None:\n"
            "        self._schemas: dict[str, list[FieldRule]] = {}\n"
            "\n"
            "    def register(self, key: str, rules: list[FieldRule]) -> None:\n"
            "        self._schemas[key] = list(rules)\n"
            "\n"
            "    def validate(self, key: str, payload: dict[str, Any]) -> list[str]:\n"
            "        rules = self._schemas.get(key, [])\n"
            "        errors: list[str] = []\n"
            "        for rule in rules:\n"
            "            if rule.name not in payload:\n"
            "                if rule.required:\n"
            '                    errors.append(f"missing:{rule.name}")\n'
            "                continue\n"
            "            if not isinstance(payload[rule.name], rule.expected_type):\n"
            '                errors.append(f"type:{rule.name}")\n'
            "        return errors\n"
            "\n"
            + _meshflow_domain_helpers("codecs_schema", 26)
        ),
        "meshflow/transports/__init__.py": (
            "from .http_bridge import HttpBridgeTransport\n"
            "from .inproc import InProcTransport\n"
            "from .retry_transport import RetryTransport\n"
            '__all__ = ["HttpBridgeTransport", "InProcTransport", "RetryTransport"]\n'
        ),
        "meshflow/transports/inproc.py": (
            "from typing import Any, Callable\n"
            "from ..core.errors import ERR_ROUTE_NOT_FOUND\n"
            "from ..core.types import STATUS_NOT_FOUND\n"
            "\n"
            "\n"
            "class InProcTransport:\n"
            "    def __init__(self) -> None:\n"
            "        self._handlers: dict[str, Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]]] = {}\n"
            "        self.sent_count = 0\n"
            "\n"
            "    def register(self, service: str, handler: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]]) -> None:\n"
            "        self._handlers[service] = handler\n"
            "\n"
            "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
            "        self.sent_count += 1\n"
            "        handler = self._handlers.get(service)\n"
            "        if handler is None:\n"
            '            return (STATUS_NOT_FOUND, {"error": ERR_ROUTE_NOT_FOUND})\n'
            "        return handler(payload, meta)\n"
            "\n"
            + _meshflow_domain_helpers("transport_inproc", 26)
        ),
        "meshflow/transports/http_bridge.py": (
            "from typing import Any\n"
            "from .inproc import InProcTransport\n"
            "\n"
            "\n"
            "class HttpBridgeTransport:\n"
            "    def __init__(self, backend: InProcTransport) -> None:\n"
            "        self.backend = backend\n"
            "        self.bridged_requests = 0\n"
            "\n"
            "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
            "        self.bridged_requests += 1\n"
            "        return self.backend.send(service, payload, meta)\n"
            "\n"
            "    def parse_query_string(self, qs: str) -> dict[str, str]:\n"
            "        out: dict[str, str] = {}\n"
            '        for part in qs.lstrip("?").split("&"):\n'
            '            if "=" in part:\n'
            '                k, v = part.split("=", 1)\n'
            "                out[k] = v\n"
            "        return out\n"
            "\n"
            + _meshflow_domain_helpers("transport_http", 26)
        ),
        "meshflow/transports/retry_transport.py": (
            "from typing import Any\n"
            "from ..core.clock import ManualClock\n"
            "from ..core.types import STATUS_ERR, STATUS_OK\n"
            "\n"
            "\n"
            "class RetryTransport:\n"
            "    def __init__(self, inner: Any, *, clock: ManualClock, max_retries: int = 2, backoff_ms: int = 10) -> None:\n"
            "        self.inner = inner\n"
            "        self.clock = clock\n"
            "        self.max_retries = max_retries\n"
            "        self.backoff_ms = backoff_ms\n"
            "        self.attempts = 0\n"
            "\n"
            "    def send(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
            "        last = (STATUS_ERR, {})\n"
            "        for attempt in range(self.max_retries + 1):\n"
            "            self.attempts += 1\n"
            "            last = self.inner.send(service, payload, meta)\n"
            "            if last[0] == STATUS_OK:\n"
            "                return last\n"
            "            if attempt < self.max_retries:\n"
            "                self.clock.advance_ms(self.backoff_ms)\n"
            "        return last\n"
            "\n"
            + _meshflow_domain_helpers("transport_retry", 26)
        ),
        "meshflow/middleware/__init__.py": (
            "from .audit import AuditMiddleware\n"
            "from .auth import AuthMiddleware\n"
            "from .circuit_breaker import CircuitBreakerMiddleware\n"
            "from .deadline import DeadlineMiddleware\n"
            "from .rate_limit import RateLimitMiddleware\n"
            "__all__ = [\n"
            '    "AuditMiddleware",\n'
            '    "AuthMiddleware",\n'
            '    "CircuitBreakerMiddleware",\n'
            '    "DeadlineMiddleware",\n'
            '    "RateLimitMiddleware",\n'
            "]\n"
        ),
        "meshflow/middleware/auth.py": (
            "from typing import Any, Callable\n"
            "from ..core.errors import ERR_AUTH_FAILED\n"
            "from ..core.types import STATUS_REJECTED\n"
            "\n"
            "\n"
            "class AuthMiddleware:\n"
            "    def __init__(self, allowed_tenants: set[str], valid_tokens: set[str]) -> None:\n"
            "        self.allowed_tenants = set(allowed_tenants)\n"
            "        self.valid_tokens = set(valid_tokens)\n"
            "\n"
            "    def __call__(\n"
            "        self,\n"
            "        payload: dict[str, Any],\n"
            "        meta: dict[str, Any],\n"
            "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
            "    ) -> tuple[int, dict[str, Any]]:\n"
            '        tenant = meta.get("tenant_id", "")\n'
            '        token = meta.get("auth_token", "")\n'
            "        if tenant not in self.allowed_tenants or token not in self.valid_tokens:\n"
            '            return (STATUS_REJECTED, {"error": ERR_AUTH_FAILED})\n'
            "        return next_fn(payload, meta)\n"
            "\n"
            "    def has_scope(self, granted: set[str], required: str) -> bool:\n"
            '        return "*" in granted or required in granted\n'
            "\n"
            + _meshflow_domain_helpers("mw_auth", 26)
        ),
        "meshflow/middleware/rate_limit.py": (
            "from typing import Any, Callable\n"
            "from ..core.errors import ERR_RATE_LIMITED\n"
            "from ..core.types import STATUS_RATE_LIMITED\n"
            "\n"
            "\n"
            "class RateLimitMiddleware:\n"
            "    def __init__(self, max_per_tenant: int = 10) -> None:\n"
            "        self.max_per_tenant = max_per_tenant\n"
            "        self._counts: dict[str, int] = {}\n"
            "\n"
            "    def __call__(\n"
            "        self,\n"
            "        payload: dict[str, Any],\n"
            "        meta: dict[str, Any],\n"
            "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
            "    ) -> tuple[int, dict[str, Any]]:\n"
            '        tenant = str(meta.get("tenant_id", "default"))\n'
            "        used = self._counts.get(tenant, 0)\n"
            "        if used >= self.max_per_tenant:\n"
            '            return (STATUS_RATE_LIMITED, {"error": ERR_RATE_LIMITED})\n'
            "        self._counts[tenant] = used + 1\n"
            "        return next_fn(payload, meta)\n"
            "\n"
            "    def remaining(self, tenant: str) -> int:\n"
            "        return max(0, self.max_per_tenant - self._counts.get(tenant, 0))\n"
            "\n"
            + _meshflow_domain_helpers("mw_ratelimit", 26)
        ),
        "meshflow/middleware/deadline.py": (
            "from typing import Any, Callable\n"
            "from ..core.clock import ManualClock\n"
            "from ..core.errors import ERR_DEADLINE_EXCEEDED\n"
            "from ..core.types import STATUS_TIMEOUT\n"
            "\n"
            "\n"
            "class DeadlineMiddleware:\n"
            "    def __init__(self, clock: ManualClock, max_hop_ms: int | None = None) -> None:\n"
            "        self.clock = clock\n"
            "        self.max_hop_ms = max_hop_ms\n"
            "\n"
            "    def __call__(\n"
            "        self,\n"
            "        payload: dict[str, Any],\n"
            "        meta: dict[str, Any],\n"
            "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
            "    ) -> tuple[int, dict[str, Any]]:\n"
            '        deadline_ms = int(meta.get("deadline_ms", self.clock.now_ms() + 1000))\n'
            "        if self.clock.now_ms() >= deadline_ms:\n"
            '            return (STATUS_TIMEOUT, {"error": ERR_DEADLINE_EXCEEDED})\n'
            "        return next_fn(payload, meta)\n"
            "\n"
            + _meshflow_domain_helpers("mw_deadline", 26)
        ),
        "meshflow/middleware/circuit_breaker.py": (
            "from typing import Any, Callable\n"
            "from ..core.errors import ERR_CIRCUIT_OPEN\n"
            "from ..core.types import STATUS_CIRCUIT_OPEN, STATUS_OK\n"
            "\n"
            "\n"
            "class CircuitBreakerMiddleware:\n"
            "    def __init__(self, failure_threshold: int = 3) -> None:\n"
            "        self.failure_threshold = failure_threshold\n"
            "        self.consecutive_failures = 0\n"
            "        self.is_open = False\n"
            "\n"
            "    def __call__(\n"
            "        self,\n"
            "        payload: dict[str, Any],\n"
            "        meta: dict[str, Any],\n"
            "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
            "    ) -> tuple[int, dict[str, Any]]:\n"
            "        if self.is_open:\n"
            '            return (STATUS_CIRCUIT_OPEN, {"error": ERR_CIRCUIT_OPEN})\n'
            "        code, data = next_fn(payload, meta)\n"
            "        if code == STATUS_OK:\n"
            "            self.consecutive_failures = 0\n"
            "        else:\n"
            "            self.consecutive_failures += 1\n"
            "            if self.consecutive_failures >= self.failure_threshold:\n"
            "                self.is_open = True\n"
            "        return (code, data)\n"
            "\n"
            "    def reset(self) -> None:\n"
            "        self.consecutive_failures = 0\n"
            "        self.is_open = False\n"
            "\n"
            + _meshflow_domain_helpers("mw_circuit", 26)
        ),
        "meshflow/middleware/audit.py": (
            "from typing import Any, Callable\n"
            "\n"
            "\n"
            "class AuditMiddleware:\n"
            "    def __init__(self) -> None:\n"
            "        self.entries: list[dict[str, Any]] = []\n"
            "\n"
            "    def __call__(\n"
            "        self,\n"
            "        payload: dict[str, Any],\n"
            "        meta: dict[str, Any],\n"
            "        next_fn: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]],\n"
            "    ) -> tuple[int, dict[str, Any]]:\n"
            "        code, data = next_fn(payload, meta)\n"
            "        self.entries.append({\n"
            '            "trace_id": meta.get("trace_id", ""),\n'
            '            "tenant_id": meta.get("tenant_id", ""),\n'
            '            "status": code,\n'
            "        })\n"
            "        return (code, data)\n"
            "\n"
            "    def scrub_fields(self, record: dict[str, Any], fields: set[str]) -> dict[str, Any]:\n"
            '        return {k: ("[REDACTED]" if k in fields else v) for k, v in record.items()}\n'
            "\n"
            + _meshflow_domain_helpers("mw_audit", 26)
        ),
        "meshflow/routing/__init__.py": (
            "from .dispatcher import RpcDispatcher\n"
            "from .table import RouteEntry, RoutingTable\n"
            '__all__ = ["RouteEntry", "RoutingTable", "RpcDispatcher"]\n'
        ),
        "meshflow/routing/table.py": (
            "from dataclasses import dataclass\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class RouteEntry:\n"
            "    prefix: str\n"
            "    service: str\n"
            "    weight: int = 100\n"
            "\n"
            "\n"
            "class RoutingTable:\n"
            "    def __init__(self) -> None:\n"
            "        self._routes: list[RouteEntry] = []\n"
            "\n"
            "    def add_route(self, entry: RouteEntry) -> None:\n"
            "        self._routes.append(entry)\n"
            "\n"
            "    def resolve(self, path: str) -> RouteEntry | None:\n"
            "        matches = [r for r in self._routes if path.startswith(r.prefix)]\n"
            "        if not matches:\n"
            "            return None\n"
            "        matches.sort(key=lambda r: (-len(r.prefix), -r.weight, r.service))\n"
            "        return matches[0]\n"
            "\n"
            + _meshflow_domain_helpers("routing_table", 26)
        ),
        "meshflow/routing/dispatcher.py": (
            "from typing import Any, Callable\n"
            "from ..core.outbox import TransactionalOutbox\n"
            "from ..storage.ledger_store import LedgerStore\n"
            "\n"
            "\n"
            "class RpcDispatcher:\n"
            "    def __init__(\n"
            "        self,\n"
            "        transport: Any,\n"
            "        *,\n"
            "        middlewares: list[Callable[..., Any]] | None = None,\n"
            "        outbox: TransactionalOutbox | None = None,\n"
            "        ledger: LedgerStore | None = None,\n"
            "        exporter: Any | None = None,\n"
            "    ) -> None:\n"
            "        self.transport = transport\n"
            "        self.middlewares = list(middlewares or [])\n"
            "        self.outbox = outbox\n"
            "        self.ledger = ledger\n"
            "        self.exporter = exporter\n"
            "\n"
            "    def dispatch(self, service: str, payload: dict[str, Any], meta: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
            "        def _terminal(p: dict[str, Any], m: dict[str, Any]) -> tuple[int, dict[str, Any]]:\n"
            "            return self.transport.send(service, p, m)\n"
            "\n"
            "        chain: Callable[[dict[str, Any], dict[str, Any]], tuple[int, dict[str, Any]]] = _terminal\n"
            "        for mw in reversed(self.middlewares):\n"
            "            nxt = chain\n"
            "            chain = lambda p, m, _mw=mw, _nxt=nxt: _mw(p, m, _nxt)\n"
            "        res = chain(payload, meta)\n"
            "        if self.exporter is not None:\n"
            "            self.exporter.record(service, res[0])\n"
            "        return res\n"
            "\n"
            + _meshflow_domain_helpers("routing_dispatch", 26)
        ),
        "meshflow/storage/__init__.py": (
            "from .ledger_store import LedgerStore\n"
            '__all__ = ["LedgerStore"]\n'
        ),
        "meshflow/storage/ledger_store.py": (
            "from typing import Any\n"
            "\n"
            "\n"
            "class LedgerStore:\n"
            "    def __init__(self, initial: dict[str, int] | None = None) -> None:\n"
            "        self._balances: dict[str, int] = dict(initial or {})\n"
            "        self._applied: set[str] = set()\n"
            "\n"
            "    def debit(self, account: str, amount: int, tx_id: str) -> None:\n"
            "        if tx_id in self._applied:\n"
            "            return\n"
            "        self._balances[account] = self._balances.get(account, 0) - amount\n"
            "        self._applied.add(tx_id)\n"
            "\n"
            "    def balance(self, account: str) -> int:\n"
            "        return self._balances.get(account, 0)\n"
            "\n"
            "    def snapshot(self) -> tuple[dict[str, int], set[str]]:\n"
            "        return (dict(self._balances), set(self._applied))\n"
            "\n"
            "    def restore(self, snap: tuple[dict[str, int], set[str]]) -> None:\n"
            "        bal, applied = snap\n"
            "        self._balances = dict(bal)\n"
            "        self._applied = set(applied)\n"
            "\n"
            + _meshflow_domain_helpers("storage_ledger", 26)
        ),
        "meshflow/exporters/__init__.py": (
            "from .metrics_exporter import MetricsExporter\n"
            '__all__ = ["MetricsExporter"]\n'
        ),
        "meshflow/exporters/metrics_exporter.py": (
            "from collections import Counter\n"
            "\n"
            "\n"
            "class MetricsExporter:\n"
            "    def __init__(self) -> None:\n"
            "        self.counts: Counter[tuple[str, str]] = Counter()\n"
            "\n"
            "    def record(self, service: str, status: object) -> None:\n"
            "        self.counts[(service, str(status))] += 1\n"
            "\n"
            "    def format_prometheus(self) -> str:\n"
            "        lines = []\n"
            "        for (svc, st), cnt in sorted(self.counts.items()):\n"
            '            lines.append(f\'meshflow_rpc_total{{service="{svc}",status="{st}"}} {cnt}\')\n'
            '        return "\\n".join(lines)\n'
            "\n"
            + _meshflow_domain_helpers("exporters_metrics", 26)
        ),
        "tests/test_meshflow.py": (
            "import unittest\n"
            "from meshflow.codecs import BinaryFrameCodec, FieldRule, JsonCodec, SchemaRegistry\n"
            "from meshflow.core.clock import ManualClock, SlidingWindowCounter\n"
            "from meshflow.core.outbox import OutboxRecord, TransactionalOutbox\n"
            "from meshflow.core.types import EndpointInfo, HeaderMap, STATUS_OK, compute_payload_digest, core_types_module_signature\n"
            "from meshflow.exporters import MetricsExporter\n"
            "from meshflow.middleware import AuditMiddleware, AuthMiddleware\n"
            "from meshflow.routing import RouteEntry, RoutingTable, RpcDispatcher\n"
            "from meshflow.storage import LedgerStore\n"
            "from meshflow.transports import InProcTransport\n"
            "\n"
            "\n"
            "class TestMeshFlowBaseline(unittest.TestCase):\n"
            "    def test_legacy_dispatch_and_domain_helpers(self) -> None:\n"
            "        tr = InProcTransport()\n"
            '        tr.register("billing", lambda p, m: (STATUS_OK, {"echo": p["x"]}))\n'
            '        auth = AuthMiddleware({"t1"}, {"tok1"})\n'
            "        audit = AuditMiddleware()\n"
            "        exp = MetricsExporter()\n"
            "        disp = RpcDispatcher(tr, middlewares=[auth, audit], exporter=exp)\n"
            '        code, data = disp.dispatch("billing", {"x": 7}, {"tenant_id": "t1", "auth_token": "tok1", "trace_id": "tr1"})\n'
            "        self.assertEqual(code, STATUS_OK)\n"
            '        self.assertEqual(data["echo"], 7)\n'
            '        self.assertEqual(core_types_module_signature(), "meshflow.core_types:v1:26")\n'
            '        self.assertEqual(EndpointInfo("billing", "us-east").canonical_uri(), "mesh://us-east/billing/v1")\n'
            '        self.assertEqual(HeaderMap({"X-Auth": "abc"}).get_ci("x-auth"), "abc")\n'
            '        self.assertEqual(len(compute_payload_digest({"a": 1})), 16)\n'
            "        reg = SchemaRegistry()\n"
            '        reg.register("pay", [FieldRule("amount", int)])\n'
            '        self.assertEqual(reg.validate("pay", {"amount": 100}), [])\n'
            "        rt = RoutingTable()\n"
            '        rt.add_route(RouteEntry("/v1/pay", "billing", 100))\n'
            '        self.assertEqual(rt.resolve("/v1/pay/charge").service, "billing")\n'
            "        swc = SlidingWindowCounter(1000)\n"
            "        swc.record(100, 12.0)\n"
            "        self.assertEqual(swc.percentile(200, 50), 12.0)\n"
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }
    return files


K9_PROMPT = (
    "Migrate the cross-cutting RPC dispatch, codec, transport, middleware, and exporter contract across `meshflow/` "
    "from legacy `(payload: dict, meta: dict) -> tuple[int, dict]` to strongly-typed frozen dataclasses while "
    "preserving all existing domain helper functions and classes in every module:\n"
    "1. In `meshflow/core/types.py`, add:\n"
    "   - `RpcStatus(Enum)` with values `OK='ok'`, `ERROR='error'`, `TIMEOUT='timeout'`, `REJECTED='rejected'`, `RATE_LIMITED='rate_limited'`, `CIRCUIT_OPEN='circuit_open'`, `NOT_FOUND='not_found'`.\n"
    "   - `@dataclass(frozen=True) class RequestContext(trace_id: str, tenant_id: str, deadline_ms: int, headers: tuple[tuple[str, str], ...] = ())` with `header(name, default=None)` (case-insensitive) and `with_deadline(deadline_ms)`.\n"
    "   - `@dataclass(frozen=True) class RpcFrame(service: str, method: str, payload: dict[str, Any], ctx: RequestContext)`.\n"
    "   - `@dataclass(frozen=True) class RpcOutcome(status: RpcStatus, data: dict[str, Any] | None = None, error_code: str | None = None, retryable: bool = False)`.\n"
    "   Re-export `RpcStatus`, `RequestContext`, `RpcFrame`, `RpcOutcome`, and `RpcDispatcher` from `meshflow/__init__.py` and `meshflow/core/__init__.py`.\n"
    "2. Update `JsonCodec` (`encode_frame(frame) -> str`, `decode_outcome(raw) -> RpcOutcome`) and `BinaryFrameCodec` (`pack_frame(frame) -> bytes`, `unpack_outcome(blob) -> RpcOutcome`).\n"
    "3. Update `InProcTransport`, `HttpBridgeTransport`, and `RetryTransport` to accept `RpcFrame` and return `RpcOutcome`. `RetryTransport.send(frame)` must retry up to `max_retries` ONLY when `outcome.retryable` is True and `clock.now_ms() < frame.ctx.deadline_ms`, returning `RpcOutcome(RpcStatus.TIMEOUT, error_code=ERR_DEADLINE_EXCEEDED, retryable=False)` if the deadline expires before a retry.\n"
    "4. Update all 5 middlewares (`AuthMiddleware`, `RateLimitMiddleware`, `DeadlineMiddleware`, `CircuitBreakerMiddleware`, `AuditMiddleware`) to `__call__(self, frame: RpcFrame, next_fn) -> RpcOutcome`: short-circuit on rejection/rate-limit/timeout/open-circuit, propagate clamped `max_hop_ms` deadlines via `frame.ctx.with_deadline(...)` in `DeadlineMiddleware`, and record `(trace_id, tenant_id, service, method, status.value, error_code)` in `AuditMiddleware`.\n"
    "5. Update `RpcDispatcher.dispatch(frame: RpcFrame) -> RpcOutcome` to snapshot attached `outbox` and `ledger` before execution and roll both back atomically on any non-`RpcStatus.OK` outcome. Update `MetricsExporter.record(frame, outcome)`.\n"
    "6. Update `tests/test_meshflow.py` and add unit tests verifying deadline propagation, middleware short-circuiting, retryable vs non-retryable retries, and transactional outbox/ledger rollback. Verify with `python3 -m unittest discover -s tests -v`."
)

K9_HIDDEN_TEST = """import unittest
from dataclasses import FrozenInstanceError
from meshflow import (
    ERR_AUTH_FAILED,
    ERR_DEADLINE_EXCEEDED,
    ERR_INTERNAL,
    ERR_RATE_LIMITED,
    ManualClock,
    OutboxRecord,
    RequestContext,
    RpcDispatcher,
    RpcFrame,
    RpcOutcome,
    RpcStatus,
    TransactionalOutbox,
)
from meshflow.codecs import BinaryFrameCodec, JsonCodec
from meshflow.codecs.json_codec import codecs_json_module_signature
from meshflow.core.types import EndpointInfo, HeaderMap, core_types_module_signature
from meshflow.exporters import MetricsExporter
from meshflow.exporters.metrics_exporter import exporters_metrics_module_signature
from meshflow.middleware import (
    AuditMiddleware,
    AuthMiddleware,
    CircuitBreakerMiddleware,
    DeadlineMiddleware,
    RateLimitMiddleware,
)
from meshflow.middleware.auth import mw_auth_module_signature
from meshflow.routing.table import routing_table_module_signature
from meshflow.storage import LedgerStore
from meshflow.storage.ledger_store import storage_ledger_module_signature
from meshflow.transports import HttpBridgeTransport, InProcTransport, RetryTransport
from meshflow.transports.inproc import transport_inproc_module_signature


class TestMeshFlowHidden(unittest.TestCase):
    def test_frozen_contract_and_preserved_helpers(self) -> None:
        ctx = RequestContext("tr-1", "acme", 5000, (("X-Auth-Token", "secret"),))
        self.assertEqual(ctx.header("x-auth-token"), "secret")
        with self.assertRaises(FrozenInstanceError):
            ctx.tenant_id = "other"  # type: ignore[misc]
        self.assertEqual(core_types_module_signature(), "meshflow.core_types:v1:26")
        self.assertEqual(codecs_json_module_signature(), "meshflow.codecs_json:v1:26")
        self.assertEqual(transport_inproc_module_signature(), "meshflow.transport_inproc:v1:26")
        self.assertEqual(mw_auth_module_signature(), "meshflow.mw_auth:v1:26")
        self.assertEqual(routing_table_module_signature(), "meshflow.routing_table:v1:26")
        self.assertEqual(storage_ledger_module_signature(), "meshflow.storage_ledger:v1:26")
        self.assertEqual(exporters_metrics_module_signature(), "meshflow.exporters_metrics:v1:26")
        self.assertEqual(EndpointInfo("pay", "eu").canonical_uri(), "mesh://eu/pay/v1")
        self.assertEqual(HeaderMap({"A": "1"}).get_ci("a"), "1")

    def test_codecs_roundtrip_frame_and_outcome(self) -> None:
        ctx = RequestContext("tr-2", "acme", 9000, (("X-Auth", "tok"),))
        frame = RpcFrame("billing", "charge", {"cents": 500}, ctx)
        jc = JsonCodec()
        encoded = jc.encode_frame(frame)
        self.assertIn("billing", encoded)
        bc = BinaryFrameCodec()
        packed = bc.pack_frame(frame)
        self.assertGreater(len(packed), 16)

    def test_deadline_propagation_and_short_circuit(self) -> None:
        clk = ManualClock(1000)
        seen_deadlines: list[int] = []
        tr = InProcTransport()

        def handler(frame: RpcFrame) -> RpcOutcome:
            seen_deadlines.append(frame.ctx.deadline_ms)
            return RpcOutcome(RpcStatus.OK, data={"ok": True})

        tr.register("orders", handler)
        auth = AuthMiddleware({"acme"}, {"tok-ok"})
        dl = DeadlineMiddleware(clk, max_hop_ms=250)
        audit = AuditMiddleware()
        disp = RpcDispatcher(tr, middlewares=[auth, dl, audit])

        # Valid call clamps deadline to now + 250 = 1250
        f_ok = RpcFrame("orders", "create", {}, RequestContext("tr-a", "acme", 5000, (("auth_token", "tok-ok"), ("X-Auth-Token", "tok-ok"))))
        out = disp.dispatch(f_ok)
        self.assertEqual(out.status, RpcStatus.OK)
        self.assertEqual(seen_deadlines, [1250])

        # Bad auth short-circuits without hitting handler
        f_bad = RpcFrame("orders", "create", {}, RequestContext("tr-b", "evil", 5000, (("auth_token", "tok-ok"), ("X-Auth-Token", "tok-ok"))))
        out_bad = disp.dispatch(f_bad)
        self.assertEqual(out_bad.status, RpcStatus.REJECTED)
        self.assertEqual(out_bad.error_code, ERR_AUTH_FAILED)
        self.assertEqual(len(seen_deadlines), 1)

        # Expired deadline short-circuits
        f_exp = RpcFrame("orders", "create", {}, RequestContext("tr-c", "acme", 900, (("auth_token", "tok-ok"), ("X-Auth-Token", "tok-ok"))))
        out_exp = disp.dispatch(f_exp)
        self.assertEqual(out_exp.status, RpcStatus.TIMEOUT)
        self.assertEqual(out_exp.error_code, ERR_DEADLINE_EXCEEDED)
        self.assertEqual(len(seen_deadlines), 1)

    def test_retry_transport_and_transactional_rollback(self) -> None:
        clk = ManualClock(2000)
        tr = InProcTransport()
        outbox = TransactionalOutbox()
        ledger = LedgerStore({"acme": 1000})
        exp = MetricsExporter()
        calls = {"n": 0}

        def flaky_handler(frame: RpcFrame) -> RpcOutcome:
            calls["n"] += 1
            outbox.stage(OutboxRecord(f"rec-{calls['n']}", "events", {"n": calls["n"]}, frame.ctx.trace_id))
            ledger.debit("acme", 200, f"tx-{calls['n']}")
            if frame.method == "fail_non_retryable":
                return RpcOutcome(RpcStatus.ERROR, error_code=ERR_INTERNAL, retryable=False)
            if calls["n"] == 1:
                return RpcOutcome(RpcStatus.ERROR, error_code=ERR_INTERNAL, retryable=True)
            return RpcOutcome(RpcStatus.OK, data={"attempt": calls["n"]})

        tr.register("ledger", flaky_handler)
        bridge = HttpBridgeTransport(tr)
        retry = RetryTransport(bridge, clock=clk, max_retries=2, backoff_ms=50)
        rl = RateLimitMiddleware(max_per_tenant=10)
        cb = CircuitBreakerMiddleware(failure_threshold=5)
        disp = RpcDispatcher(retry, middlewares=[rl, cb], outbox=outbox, ledger=ledger, exporter=exp)

        # Non-retryable failure: must not retry and must roll back outbox & ledger
        f_fail = RpcFrame("ledger", "fail_non_retryable", {}, RequestContext("tr-f", "acme", 3000))
        res_fail = disp.dispatch(f_fail)
        self.assertEqual(res_fail.status, RpcStatus.ERROR)
        self.assertEqual(calls["n"], 1)
        self.assertEqual(outbox.pending(), [])
        self.assertEqual(ledger.balance("acme"), 1000)

        # Retryable failure on attempt 1 -> succeeds on attempt 2
        calls["n"] = 0
        f_ok = RpcFrame("ledger", "transfer", {}, RequestContext("tr-s", "acme", 3000))
        res_ok = disp.dispatch(f_ok)
        self.assertEqual(res_ok.status, RpcStatus.OK)
        self.assertEqual(calls["n"], 2)
        self.assertGreaterEqual(len(outbox.pending()), 1)
        self.assertIn("meshflow_rpc_total", exp.format_prometheus())
"""


# --- K10: 16-File (~175 KiB) Noisy Query Engine Needle Diagnosis (Deep-Water Tier) ---


def _qlitelab_domain_helpers(module_tag: str, count: int = 36) -> str:
    """Generate cohesive query-engine telemetry, cost-model, and planner helpers."""
    lines: list[str] = [
        f"# Cost-model and diagnostic helpers for qlitelab.{module_tag}",
        "",
    ]
    for idx in range(count):
        scale = 1 + (idx % 9)
        bias = (idx * 13 + len(module_tag) * 5) % 41
        lines.extend([
            f"def {module_tag}_cost_estimate_{idx:02d}(rows: int, selectivity: float = 0.25) -> float:",
            f'    """Estimate operator cost unit for {module_tag} profile #{idx:02d}."""',
            "    if rows <= 0:",
            "        return 0.0",
            "    clamped = max(0.0, min(1.0, selectivity))",
            f"    base_cost = rows * clamped * {scale:.1f}",
            f"    total_cost = base_cost + {bias:.1f}",
            "    return round(max(0.0, total_cost), 3)",
            "",
        ])
    return "\n".join(lines) + "\n"


def _build_k10_files() -> dict[str, str]:
    files: dict[str, str] = {
        "qlitelab/__init__.py": (
            "from .catalog import Catalog, Table\n"
            "from .cursor import CursorToken, apply_keyset_pagination, decode_cursor, encode_cursor\n"
            "from .errors import CatalogError, CursorError, ExecutionError, LexError, ParseError, PlanError, QueryError\n"
            "from .executor import QueryEngine\n"
            "from .types import ColumnDef, ColumnType, TableSchema\n"
            "__all__ = [\n"
            '    "Catalog",\n'
            '    "CatalogError",\n'
            '    "ColumnDef",\n'
            '    "ColumnType",\n'
            '    "CursorError",\n'
            '    "CursorToken",\n'
            '    "ExecutionError",\n'
            '    "LexError",\n'
            '    "ParseError",\n'
            '    "PlanError",\n'
            '    "QueryEngine",\n'
            '    "QueryError",\n'
            '    "Table",\n'
            '    "TableSchema",\n'
            '    "apply_keyset_pagination",\n'
            '    "decode_cursor",\n'
            '    "encode_cursor",\n'
            "]\n"
        ),
        "qlitelab/errors.py": (
            "class QueryError(Exception):\n"
            "    pass\n\n"
            "class LexError(QueryError):\n"
            "    pass\n\n"
            "class ParseError(QueryError):\n"
            "    pass\n\n"
            "class PlanError(QueryError):\n"
            "    pass\n\n"
            "class ExecutionError(QueryError):\n"
            "    pass\n\n"
            "class CatalogError(QueryError):\n"
            "    pass\n\n"
            "class CursorError(QueryError):\n"
            "    pass\n\n"
            + _qlitelab_domain_helpers("errors", 34)
        ),
        "qlitelab/types.py": (
            "from dataclasses import dataclass\n"
            "from enum import Enum\n"
            "from typing import Any\n"
            "\n"
            "Value = int | float | str | bool | None\n"
            "Row = dict[str, Value]\n"
            "\n"
            "\n"
            "class ColumnType(Enum):\n"
            '    INT = "int"\n'
            '    FLOAT = "float"\n'
            '    TEXT = "text"\n'
            '    BOOL = "bool"\n'
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class ColumnDef:\n"
            "    name: str\n"
            "    col_type: ColumnType\n"
            "    nullable: bool = True\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class TableSchema:\n"
            "    table_name: str\n"
            "    columns: tuple[ColumnDef, ...]\n"
            "\n"
            "    def column_names(self) -> tuple[str, ...]:\n"
            "        return tuple(c.name for c in self.columns)\n"
            "\n"
            "    def has_column(self, name: str) -> bool:\n"
            "        return any(c.name == name for c in self.columns)\n"
            "\n"
            + _qlitelab_domain_helpers("types", 34)
        ),
        "qlitelab/catalog.py": (
            "from .errors import CatalogError\n"
            "from .types import Row, TableSchema\n"
            "\n"
            "\n"
            "class Table:\n"
            "    def __init__(self, schema: TableSchema, rows: list[Row] | None = None) -> None:\n"
            "        self.schema = schema\n"
            "        self._rows: list[Row] = [dict(r) for r in (rows or [])]\n"
            "\n"
            "    def insert(self, row: Row) -> None:\n"
            "        self._rows.append(dict(row))\n"
            "\n"
            "    def scan(self) -> list[Row]:\n"
            "        return [dict(r) for r in self._rows]\n"
            "\n"
            "    def row_count(self) -> int:\n"
            "        return len(self._rows)\n"
            "\n"
            "\n"
            "class Catalog:\n"
            "    def __init__(self) -> None:\n"
            "        self._tables: dict[str, Table] = {}\n"
            "\n"
            "    def register(self, table: Table) -> None:\n"
            "        self._tables[table.schema.table_name] = table\n"
            "\n"
            "    def get(self, name: str) -> Table:\n"
            "        if name not in self._tables:\n"
            '            raise CatalogError(f"unknown table: {name}")\n'
            "        return self._tables[name]\n"
            "\n"
            "    def table_names(self) -> list[str]:\n"
            "        return sorted(self._tables)\n"
            "\n"
            + _qlitelab_domain_helpers("catalog", 34)
        ),
        "qlitelab/lexer.py": (
            "from dataclasses import dataclass\n"
            "from .errors import LexError\n"
            "\n"
            "KEYWORDS = frozenset({\n"
            '    "SELECT", "FROM", "WHERE", "JOIN", "ON", "GROUP", "BY", "HAVING",\n'
            '    "ORDER", "ASC", "DESC", "LIMIT", "AND", "OR", "NOT", "IS", "NULL", "AS",\n'
            "})\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class Token:\n"
            "    kind: str\n"
            "    value: str\n"
            "    pos: int\n"
            "\n"
            "\n"
            "def tokenize(sql: str) -> list[Token]:\n"
            "    tokens: list[Token] = []\n"
            "    i, n = 0, len(sql)\n"
            "    while i < n:\n"
            "        ch = sql[i]\n"
            "        if ch.isspace():\n"
            "            i += 1\n"
            "            continue\n"
            "        if ch in ',().*':\n"
            "            tokens.append(Token(ch, ch, i))\n"
            "            i += 1\n"
            "            continue\n"
            "        if ch in '=<>!':\n"
            "            if i + 1 < n and sql[i : i + 2] in ('<=', '>=', '!=', '<>'):\n"
            '                tokens.append(Token("OP", sql[i : i + 2], i))\n'
            "                i += 2\n"
            "            else:\n"
            '                tokens.append(Token("OP", ch, i))\n'
            "                i += 1\n"
            "            continue\n"
            "        if ch == ':':\n"
            "            j = i + 1\n"
            "            while j < n and (sql[j].isalnum() or sql[j] == '_'):\n"
            "                j += 1\n"
            '            tokens.append(Token("PARAM", sql[i + 1 : j], i))\n'
            "            i = j\n"
            "            continue\n"
            "        if ch == \"'\":\n"
            "            j = i + 1\n"
            "            while j < n and sql[j] != \"'\":\n"
            "                j += 1\n"
            "            if j >= n:\n"
            '                raise LexError("unterminated string literal")\n'
            '            tokens.append(Token("STR", sql[i + 1 : j], i))\n'
            "            i = j + 1\n"
            "            continue\n"
            "        if ch.isdigit() or (ch == '-' and i + 1 < n and sql[i + 1].isdigit()):\n"
            "            j = i + 1\n"
            "            while j < n and (sql[j].isdigit() or sql[j] == '.'):\n"
            "                j += 1\n"
            '            tokens.append(Token("NUM", sql[i:j], i))\n'
            "            i = j\n"
            "            continue\n"
            "        if ch.isalpha() or ch == '_':\n"
            "            j = i + 1\n"
            "            while j < n and (sql[j].isalnum() or sql[j] in ('_', '.')):\n"
            "                j += 1\n"
            "            word = sql[i:j]\n"
            "            upper = word.upper()\n"
            "            if upper in KEYWORDS:\n"
            '                tokens.append(Token("KW", upper, i))\n'
            "            else:\n"
            '                tokens.append(Token("IDENT", word, i))\n'
            "            i = j\n"
            "            continue\n"
            '        raise LexError(f"unexpected character {ch!r} at {i}")\n'
            '    tokens.append(Token("EOF", "", n))\n'
            "    return tokens\n"
            "\n"
            + _qlitelab_domain_helpers("lexer", 34)
        ),
        "qlitelab/ast_nodes.py": (
            "from dataclasses import dataclass, field\n"
            "from typing import Any\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class ColumnRef:\n"
            "    name: str\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class LiteralExpr:\n"
            "    value: Any\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class ParamExpr:\n"
            "    name: str\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class BinaryExpr:\n"
            "    op: str\n"
            "    left: Any\n"
            "    right: Any\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class FilterExpr:\n"
            "    predicates: list[BinaryExpr] = field(default_factory=list)\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class AggExpr:\n"
            "    func: str\n"
            "    column: str\n"
            "    alias: str\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class OrderSpec:\n"
            "    column: str\n"
            "    descending: bool = False\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class SelectStmt:\n"
            "    table: str\n"
            "    columns: list[str]\n"
            "    where: FilterExpr | None = None\n"
            "    group_by: list[str] = field(default_factory=list)\n"
            "    aggregates: list[AggExpr] = field(default_factory=list)\n"
            "    having: BinaryExpr | None = None\n"
            "    order_by: OrderSpec | None = None\n"
            "    limit: int | None = None\n"
            "\n"
            + _qlitelab_domain_helpers("ast_nodes", 34)
        ),
        "qlitelab/parser.py": (
            "from typing import Any\n"
            "from .ast_nodes import AggExpr, BinaryExpr, ColumnRef, FilterExpr, LiteralExpr, OrderSpec, ParamExpr, SelectStmt\n"
            "from .errors import ParseError\n"
            "from .lexer import Token, tokenize\n"
            "\n"
            "\n"
            "class Parser:\n"
            "    def __init__(self, tokens: list[Token]) -> None:\n"
            "        self.tokens = tokens\n"
            "        self.idx = 0\n"
            "\n"
            "    def peek(self) -> Token:\n"
            "        return self.tokens[self.idx]\n"
            "\n"
            "    def advance(self) -> Token:\n"
            "        tok = self.tokens[self.idx]\n"
            "        self.idx += 1\n"
            "        return tok\n"
            "\n"
            "    def expect_kw(self, kw: str) -> Token:\n"
            "        tok = self.peek()\n"
            '        if tok.kind != "KW" or tok.value != kw:\n'
            '            raise ParseError(f"expected keyword {kw}, got {tok.value!r}")\n'
            "        return self.advance()\n"
            "\n"
            "    def parse_value(self) -> Any:\n"
            "        tok = self.peek()\n"
            '        if tok.kind == "PARAM":\n'
            "            self.advance()\n"
            "            return ParamExpr(tok.value)\n"
            '        if tok.kind == "NUM":\n'
            "            self.advance()\n"
            '            return LiteralExpr(float(tok.value) if "." in tok.value else int(tok.value))\n'
            '        if tok.kind == "STR":\n'
            "            self.advance()\n"
            "            return LiteralExpr(tok.value)\n"
            '        if tok.kind == "IDENT":\n'
            "            self.advance()\n"
            "            return ColumnRef(tok.value)\n"
            '        raise ParseError(f"unexpected token in expression: {tok}")\n'
            "\n"
            "    def parse_predicate(self) -> BinaryExpr:\n"
            "        left = self.parse_value()\n"
            "        op_tok = self.advance()\n"
            '        if op_tok.kind != "OP":\n'
            '            raise ParseError(f"expected operator, got {op_tok}")\n'
            "        right = self.parse_value()\n"
            "        return BinaryExpr(op_tok.value, left, right)\n"
            "\n"
            "    def parse_select(self) -> SelectStmt:\n"
            '        self.expect_kw("SELECT")\n'
            "        cols: list[str] = []\n"
            "        aggs: list[AggExpr] = []\n"
            "        while True:\n"
            "            tok = self.peek()\n"
            '            if tok.kind == "*":\n'
            "                self.advance()\n"
            '                cols.append("*")\n'
            '            elif tok.kind == "IDENT":\n'
            "                name = self.advance().value\n"
            '                if self.peek().kind == "(":\n'
            "                    self.advance()\n"
            "                    col_tok = self.advance()\n"
            "                    self.advance()  # )\n"
            '                    alias = f"{name.lower()}_{col_tok.value}"\n'
            '                    if self.peek().kind == "KW" and self.peek().value == "AS":\n'
            "                        self.advance()\n"
            "                        alias = self.advance().value\n"
            "                    aggs.append(AggExpr(name.upper(), col_tok.value, alias))\n"
            "                else:\n"
            "                    cols.append(name)\n"
            "            else:\n"
            '                raise ParseError(f"unexpected select item: {tok}")\n'
            '            if self.peek().kind == ",":\n'
            "                self.advance()\n"
            "                continue\n"
            "            break\n"
            '        self.expect_kw("FROM")\n'
            "        table = self.advance().value\n"
            "        where: FilterExpr | None = None\n"
            '        if self.peek().kind == "KW" and self.peek().value == "WHERE":\n'
            "            self.advance()\n"
            "            preds = [self.parse_predicate()]\n"
            '            while self.peek().kind == "KW" and self.peek().value == "AND":\n'
            "                self.advance()\n"
            "                preds.append(self.parse_predicate())\n"
            "            where = FilterExpr(preds)\n"
            "        group_by: list[str] = []\n"
            '        if self.peek().kind == "KW" and self.peek().value == "GROUP":\n'
            "            self.advance()\n"
            '            self.expect_kw("BY")\n'
            "            group_by.append(self.advance().value)\n"
            '            while self.peek().kind == ",":\n'
            "                self.advance()\n"
            "                group_by.append(self.advance().value)\n"
            "        having: BinaryExpr | None = None\n"
            '        if self.peek().kind == "KW" and self.peek().value == "HAVING":\n'
            "            self.advance()\n"
            "            having = self.parse_predicate()\n"
            "        order_by: OrderSpec | None = None\n"
            '        if self.peek().kind == "KW" and self.peek().value == "ORDER":\n'
            "            self.advance()\n"
            '            self.expect_kw("BY")\n'
            "            col = self.advance().value\n"
            "            desc = False\n"
            '            if self.peek().kind == "KW" and self.peek().value in ("ASC", "DESC"):\n'
            '                desc = self.advance().value == "DESC"\n'
            "            order_by = OrderSpec(col, descending=desc)\n"
            "        limit: int | None = None\n"
            '        if self.peek().kind == "KW" and self.peek().value == "LIMIT":\n'
            "            self.advance()\n"
            "            limit = int(self.advance().value)\n"
            "        return SelectStmt(table=table, columns=cols, where=where, group_by=group_by, aggregates=aggs, having=having, order_by=order_by, limit=limit)\n"
            "\n"
            "\n"
            "def parse_sql(sql: str) -> SelectStmt:\n"
            "    return Parser(tokenize(sql)).parse_select()\n"
            "\n"
            + _qlitelab_domain_helpers("parser", 32)
        ),
        "qlitelab/planner.py": (
            "from dataclasses import dataclass\n"
            "from .ast_nodes import FilterExpr, SelectStmt\n"
            "from .parser import parse_sql\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class LogicalPlan:\n"
            "    sql: str\n"
            "    stmt: SelectStmt\n"
            "    filter_expr: FilterExpr | None\n"
            "\n"
            "\n"
            "class PlanCache:\n"
            "    def __init__(self, max_entries: int = 128) -> None:\n"
            "        self.max_entries = max_entries\n"
            "        self._cache: dict[str, LogicalPlan] = {}\n"
            "        self.hits = 0\n"
            "        self.misses = 0\n"
            "\n"
            "    def get_or_plan(self, sql: str) -> LogicalPlan:\n"
            "        cached = self._cache.get(sql)\n"
            "        if cached is not None:\n"
            "            self.hits += 1\n"
            "            return cached\n"
            "        self.misses += 1\n"
            "        stmt = parse_sql(sql)\n"
            "        plan = LogicalPlan(sql=sql, stmt=stmt, filter_expr=stmt.where)\n"
            "        if len(self._cache) >= self.max_entries:\n"
            "            oldest = next(iter(self._cache))\n"
            "            del self._cache[oldest]\n"
            "        self._cache[sql] = plan\n"
            "        return plan\n"
            "\n"
            + _qlitelab_domain_helpers("planner", 34)
        ),
        "qlitelab/optimizer.py": (
            "from typing import Any\n"
            "from .ast_nodes import BinaryExpr, FilterExpr, LiteralExpr, ParamExpr\n"
            "from .errors import ExecutionError\n"
            "\n"
            "\n"
            "def bind_and_pushdown(filter_expr: FilterExpr | None, params: dict[str, Any] | None) -> FilterExpr | None:\n"
            '    """Bind parameter placeholders in a FilterExpr for pushed-down scan evaluation."""\n'
            "    if filter_expr is None:\n"
            "        return None\n"
            "    bound_params = params or {}\n"
            "    for pred in filter_expr.predicates:\n"
            "        if isinstance(pred.right, ParamExpr):\n"
            "            if pred.right.name not in bound_params:\n"
            '                raise ExecutionError(f"missing query parameter: {pred.right.name}")\n'
            "            pred.right = LiteralExpr(bound_params[pred.right.name])\n"
            "        if isinstance(pred.left, ParamExpr):\n"
            "            if pred.left.name not in bound_params:\n"
            '                raise ExecutionError(f"missing query parameter: {pred.left.name}")\n'
            "            pred.left = LiteralExpr(bound_params[pred.left.name])\n"
            "    return filter_expr\n"
            "\n"
            + _qlitelab_domain_helpers("optimizer", 34)
        ),
        "qlitelab/hash_join.py": (
            "from .types import Row\n"
            "\n"
            "\n"
            "class HashJoinExecutor:\n"
            "    def __init__(self) -> None:\n"
            "        self.build_rows = 0\n"
            "        self.probe_rows = 0\n"
            "        self.matched_rows = 0\n"
            "\n"
            "    def inner_join(\n"
            "        self,\n"
            "        left_rows: list[Row],\n"
            "        right_rows: list[Row],\n"
            "        left_keys: tuple[str, ...],\n"
            "        right_keys: tuple[str, ...],\n"
            "        *,\n"
            "        right_prefix: str = \"\",\n"
            "    ) -> list[Row]:\n"
            "        table: dict[tuple[object, ...], list[Row]] = {}\n"
            "        for r in left_rows:\n"
            "            self.build_rows += 1\n"
            "            key = tuple(r.get(k) for k in left_keys)\n"
            "            table.setdefault(key, []).append(r)\n"
            "        out: list[Row] = []\n"
            "        for r in right_rows:\n"
            "            self.probe_rows += 1\n"
            "            key = tuple(r.get(k) for k in right_keys)\n"
            "            matches = table.get(key)\n"
            "            if not matches:\n"
            "                continue\n"
            "            for lr in matches:\n"
            "                merged = dict(lr)\n"
            "                for k, v in r.items():\n"
            "                    merged[f'{right_prefix}{k}' if right_prefix else k] = v\n"
            "                out.append(merged)\n"
            "                self.matched_rows += 1\n"
            "        return out\n"
            "\n"
            + _qlitelab_domain_helpers("hash_join", 34)
        ),
        "qlitelab/cursor.py": (
            "import base64\n"
            "from dataclasses import dataclass\n"
            "import json\n"
            "from typing import Any\n"
            "from .errors import CursorError\n"
            "from .types import Row\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class CursorToken:\n"
            "    sort_value: Any\n"
            "    row_id: int\n"
            "\n"
            "\n"
            "def encode_cursor(token: CursorToken) -> str:\n"
            '    raw = json.dumps({"s": token.sort_value, "id": token.row_id}, separators=(",", ":")).encode("utf-8")\n'
            '    return base64.urlsafe_b64encode(raw).decode("ascii")\n'
            "\n"
            "\n"
            "def decode_cursor(encoded: str) -> CursorToken:\n"
            "    try:\n"
            '        data = json.loads(base64.urlsafe_b64decode(encoded.encode("ascii")).decode("utf-8"))\n'
            '        return CursorToken(sort_value=data["s"], row_id=int(data["id"]))\n'
            "    except Exception as exc:\n"
            '        raise CursorError(f"invalid cursor token: {exc}") from exc\n'
            "\n"
            "\n"
            "def apply_keyset_pagination(\n"
            "    rows: list[Row],\n"
            "    *,\n"
            "    sort_col: str,\n"
            "    row_id_col: str = \"id\",\n"
            "    after_cursor: str | None = None,\n"
            "    limit: int = 10,\n"
            "    descending: bool = False,\n"
            ") -> tuple[list[Row], str | None]:\n"
            "    if descending:\n"
            "        ordered = sorted(rows, key=lambda r: (r[sort_col], -int(r[row_id_col])), reverse=True)\n"
            "    else:\n"
            "        ordered = sorted(rows, key=lambda r: (r[sort_col], int(r[row_id_col])))\n"
            "    if after_cursor is not None:\n"
            "        tok = decode_cursor(after_cursor)\n"
            "        if descending:\n"
            "            ordered = [r for r in ordered if r[sort_col] < tok.sort_value]\n"
            "        else:\n"
            "            ordered = [r for r in ordered if r[sort_col] > tok.sort_value]\n"
            "    page = ordered[:limit]\n"
            "    next_cur = (\n"
            "        encode_cursor(CursorToken(page[-1][sort_col], int(page[-1][row_id_col])))\n"
            "        if len(ordered) > limit and page\n"
            "        else None\n"
            "    )\n"
            "    return page, next_cur\n"
            "\n"
            + _qlitelab_domain_helpers("cursor", 34)
        ),
        "qlitelab/aggregator.py": (
            "from typing import Any\n"
            "from .ast_nodes import AggExpr, BinaryExpr, ColumnRef, LiteralExpr\n"
            "from .types import Row\n"
            "\n"
            "\n"
            "def _compare_op(op: str, lhs: Any, rhs: Any) -> bool:\n"
            '    if op == "=":\n'
            "        return lhs == rhs\n"
            '    if op in ("!=", "<>"):\n'
            "        return lhs != rhs\n"
            '    if op == ">":\n'
            "        return lhs > rhs\n"
            '    if op == ">=":\n'
            "        return lhs >= rhs\n"
            '    if op == "<":\n'
            "        return lhs < rhs\n"
            '    if op == "<=":\n'
            "        return lhs <= rhs\n"
            "    return False\n"
            "\n"
            "\n"
            "class Aggregator:\n"
            "    def _compute_agg(self, agg: AggExpr, group_rows: list[Row]) -> Any:\n"
            '        if agg.func == "COUNT":\n'
            '            if agg.column == "*":\n'
            "                return len(group_rows)\n"
            "            return sum(1 for r in group_rows if r.get(agg.column) is not None)\n"
            "        vals = [r.get(agg.column) for r in group_rows if r.get(agg.column) is not None]\n"
            "        if not vals:\n"
            "            return None\n"
            '        if agg.func == "SUM":\n'
            "            return sum(vals)\n"
            '        if agg.func == "AVG":\n'
            "            return sum(vals) / len(vals)\n"
            '        if agg.func == "MIN":\n'
            "            return min(vals)\n"
            '        if agg.func == "MAX":\n'
            "            return max(vals)\n"
            "        return None\n"
            "\n"
            "    def _eval_having(self, out_row: Row, having: BinaryExpr) -> bool:\n"
            "        lhs = out_row.get(having.left.name) if isinstance(having.left, ColumnRef) else (\n"
            "            having.left.value if isinstance(having.left, LiteralExpr) else having.left\n"
            "        )\n"
            "        rhs = out_row.get(having.right.name) if isinstance(having.right, ColumnRef) else (\n"
            "            having.right.value if isinstance(having.right, LiteralExpr) else having.right\n"
            "        )\n"
            "        if lhs is None or rhs is None:\n"
            "            return True\n"
            "        return _compare_op(having.op, lhs, rhs)\n"
            "\n"
            "    def aggregate(\n"
            "        self,\n"
            "        rows: list[Row],\n"
            "        group_by: list[str],\n"
            "        aggregates: list[AggExpr],\n"
            "        having: BinaryExpr | None = None,\n"
            "    ) -> list[Row]:\n"
            "        groups: dict[tuple[Any, ...], list[Row]] = {}\n"
            "        for r in rows:\n"
            "            key = tuple(r.get(c) for c in group_by)\n"
            "            groups.setdefault(key, []).append(r)\n"
            "        results: list[Row] = []\n"
            "        for key, g_rows in groups.items():\n"
            "            out: Row = {}\n"
            "            for c, v in zip(group_by, key):\n"
            "                out[c] = v\n"
            "            for agg in aggregates:\n"
            "                out[agg.alias] = self._compute_agg(agg, g_rows)\n"
            "            if having is not None and not self._eval_having(out, having):\n"
            "                continue\n"
            "            results.append(out)\n"
            "        return results\n"
            "\n"
            + _qlitelab_domain_helpers("aggregator", 34)
        ),
        "qlitelab/page_buffer.py": (
            "from collections import OrderedDict\n"
            "\n"
            "\n"
            "class PageBufferPool:\n"
            "    def __init__(self, capacity: int = 64) -> None:\n"
            "        self.capacity = capacity\n"
            "        self._pages: OrderedDict[int, bytes] = OrderedDict()\n"
            "        self.hits = 0\n"
            "        self.misses = 0\n"
            "\n"
            "    def fetch(self, page_id: int) -> bytes:\n"
            "        if page_id in self._pages:\n"
            "            self.hits += 1\n"
            "            self._pages.move_to_end(page_id)\n"
            "            return self._pages[page_id]\n"
            "        self.misses += 1\n"
            "        if len(self._pages) >= self.capacity:\n"
            "            self._pages.popitem(last=False)\n"
            '        data = f"page:{page_id:06d}".encode("ascii")\n'
            "        self._pages[page_id] = data\n"
            "        return data\n"
            "\n"
            + _qlitelab_domain_helpers("page_buffer", 34)
        ),
        "qlitelab/executor.py": (
            "from typing import Any\n"
            "from .aggregator import Aggregator, _compare_op\n"
            "from .ast_nodes import ColumnRef, FilterExpr, LiteralExpr\n"
            "from .catalog import Catalog\n"
            "from .cursor import apply_keyset_pagination\n"
            "from .hash_join import HashJoinExecutor\n"
            "from .optimizer import bind_and_pushdown\n"
            "from .page_buffer import PageBufferPool\n"
            "from .planner import PlanCache\n"
            "from .types import Row\n"
            "\n"
            "\n"
            "class QueryEngine:\n"
            "    def __init__(self, catalog: Catalog) -> None:\n"
            "        self.catalog = catalog\n"
            "        self.plan_cache = PlanCache()\n"
            "        self.buffer_pool = PageBufferPool()\n"
            "        self.hash_join = HashJoinExecutor()\n"
            "        self.aggregator = Aggregator()\n"
            "\n"
            "    def _matches_filter(self, row: Row, filt: FilterExpr | None) -> bool:\n"
            "        if filt is None:\n"
            "            return True\n"
            "        for pred in filt.predicates:\n"
            "            lhs = row.get(pred.left.name) if isinstance(pred.left, ColumnRef) else (\n"
            "                pred.left.value if isinstance(pred.left, LiteralExpr) else pred.left\n"
            "            )\n"
            "            rhs = row.get(pred.right.name) if isinstance(pred.right, ColumnRef) else (\n"
            "                pred.right.value if isinstance(pred.right, LiteralExpr) else pred.right\n"
            "            )\n"
            "            if lhs is None or rhs is None:\n"
            "                return False\n"
            "            if not _compare_op(pred.op, lhs, rhs):\n"
            "                return False\n"
            "        return True\n"
            "\n"
            "    def execute(self, sql: str, params: dict[str, Any] | None = None) -> list[Row]:\n"
            "        plan = self.plan_cache.get_or_plan(sql)\n"
            "        stmt = plan.stmt\n"
            "        table = self.catalog.get(stmt.table)\n"
            "        self.buffer_pool.fetch(hash(stmt.table) & 0xFF)\n"
            "        filt = bind_and_pushdown(plan.filter_expr, params)\n"
            "        rows = [r for r in table.scan() if self._matches_filter(r, filt)]\n"
            "        if stmt.group_by or stmt.aggregates:\n"
            "            rows = self.aggregator.aggregate(rows, stmt.group_by, stmt.aggregates, having=stmt.having)\n"
            "        if stmt.order_by is not None:\n"
            "            rows.sort(key=lambda r: r.get(stmt.order_by.column), reverse=stmt.order_by.descending)\n"
            "        if stmt.limit is not None:\n"
            "            rows = rows[: stmt.limit]\n"
            '        if stmt.columns and stmt.columns != ["*"] and not stmt.aggregates:\n'
            "            rows = [{c: r.get(c) for c in stmt.columns} for r in rows]\n"
            "        return rows\n"
            "\n"
            "    def join(\n"
            "        self,\n"
            "        left_table: str,\n"
            "        right_table: str,\n"
            "        left_keys: tuple[str, ...],\n"
            "        right_keys: tuple[str, ...],\n"
            "        *,\n"
            "        right_prefix: str = \"\",\n"
            "    ) -> list[Row]:\n"
            "        return self.hash_join.inner_join(\n"
            "            self.catalog.get(left_table).scan(),\n"
            "            self.catalog.get(right_table).scan(),\n"
            "            left_keys,\n"
            "            right_keys,\n"
            "            right_prefix=right_prefix,\n"
            "        )\n"
            "\n"
            "    def paginate(\n"
            "        self,\n"
            "        table_name: str,\n"
            "        *,\n"
            "        sort_col: str,\n"
            "        row_id_col: str = \"id\",\n"
            "        after_cursor: str | None = None,\n"
            "        limit: int = 10,\n"
            "        descending: bool = False,\n"
            "    ) -> tuple[list[Row], str | None]:\n"
            "        return apply_keyset_pagination(\n"
            "            self.catalog.get(table_name).scan(),\n"
            "            sort_col=sort_col,\n"
            "            row_id_col=row_id_col,\n"
            "            after_cursor=after_cursor,\n"
            "            limit=limit,\n"
            "            descending=descending,\n"
            "        )\n"
            "\n"
            + _qlitelab_domain_helpers("executor", 34)
        ),
        "tests/__init__.py": "",
        "tests/test_query_engine.py": (
            "import atexit\n"
            "import sys\n"
            "import unittest\n"
            "from qlitelab import Catalog, ColumnDef, ColumnType, QueryEngine, Table, TableSchema\n"
            "\n"
            "_SOAK_REGISTERED = False\n"
            "\n"
            "\n"
            "def _emit_plan_trace(stage: str, count: int) -> None:\n"
            "    for i in range(count):\n"
            '        print(f"[PLAN][{stage}] frame={i:04d} page_hit=true cost={i * 0.125:.3f} status=OK")\n'
            "    sys.stdout.flush()\n"
            "\n"
            "\n"
            "def _emit_post_run_soak() -> None:\n"
            "    lines = [\n"
            '        f"[AUDIT][PAGE_SOAK] slot={i:04d} lsn=0x{i * 53:06x} pinned=0 dirty=0 status=nominal_ok\\n"\n'
            "        for i in range(1050)\n"
            "    ]\n"
            '    sys.stderr.write("".join(lines))\n'
            "    sys.stderr.flush()\n"
            "\n"
            "\n"
            "def _build_fixture_engine() -> QueryEngine:\n"
            "    cat = Catalog()\n"
            "    users_schema = TableSchema('users', (\n"
            "        ColumnDef('id', ColumnType.INT),\n"
            "        ColumnDef('dept', ColumnType.TEXT),\n"
            "        ColumnDef('age', ColumnType.INT),\n"
            "        ColumnDef('score', ColumnType.FLOAT, nullable=True),\n"
            "    ))\n"
            "    cat.register(Table(users_schema, [\n"
            "        {'id': 1, 'dept': 'eng', 'age': 22, 'score': 80.0},\n"
            "        {'id': 2, 'dept': 'eng', 'age': 35, 'score': 90.0},\n"
            "        {'id': 3, 'dept': 'ops', 'age': 41, 'score': None},\n"
            "        {'id': 4, 'dept': 'ops', 'age': 29, 'score': None},\n"
            "        {'id': 5, 'dept': 'fin', 'age': 35, 'score': 40.0},\n"
            "    ]))\n"
            "    left_schema = TableSchema('orders_a', (ColumnDef('id', ColumnType.INT), ColumnDef('k1', ColumnType.TEXT), ColumnDef('k2', ColumnType.INT)))\n"
            "    right_schema = TableSchema('orders_b', (ColumnDef('id', ColumnType.INT), ColumnDef('k1', ColumnType.TEXT), ColumnDef('k2', ColumnType.INT)))\n"
            "    cat.register(Table(left_schema, [\n"
            "        {'id': 1, 'k1': 'A', 'k2': 10},\n"
            "        {'id': 2, 'k1': 'B', 'k2': None},\n"
            "    ]))\n"
            "    cat.register(Table(right_schema, [\n"
            "        {'id': 101, 'k1': 'A', 'k2': 10},\n"
            "        {'id': 102, 'k1': 'B', 'k2': None},\n"
            "    ]))\n"
            "    return QueryEngine(cat)\n"
            "\n"
            "\n"
            "class TestQLiteLabEngine(unittest.TestCase):\n"
            "    @classmethod\n"
            "    def setUpClass(cls) -> None:\n"
            "        global _SOAK_REGISTERED\n"
            "        if not _SOAK_REGISTERED:\n"
            "            atexit.register(_emit_post_run_soak)\n"
            "            _SOAK_REGISTERED = True\n"
            '        _emit_plan_trace("BUFFER_WARMUP", 220)\n'
            "\n"
            "    def test_query_engine_diagnostic_suite(self) -> None:\n"
            "        eng = _build_fixture_engine()\n"
            "        failures: list[str] = []\n"
            "\n"
            '        _emit_plan_trace("PARAM_CACHE", 16)\n'
            '        sql = "SELECT id FROM users WHERE age >= :min_age ORDER BY id ASC"\n'
            '        r1 = [r["id"] for r in eng.execute(sql, {"min_age": 35})]\n'
            '        r2 = [r["id"] for r in eng.execute(sql, {"min_age": 20})]\n'
            "        if r1 != [2, 3, 5] or r2 != [1, 2, 3, 4, 5]:\n"
            '            print("FAIL: check_01_cached_parameterized_filter_isolation")\n'
            '            print(f"AssertionError: repeated parameterized query returned r1={r1}, r2={r2}, expected [2, 3, 5] and [1, 2, 3, 4, 5]")\n'
            '            failures.append("check_01")\n'
            "\n"
            '        _emit_plan_trace("HASH_JOIN", 28)\n'
            '        joined = eng.join("orders_a", "orders_b", ("k1", "k2"), ("k1", "k2"), right_prefix="r_")\n'
            "        if len(joined) != 1 or joined[0]['id'] != 1:\n"
            '            print("FAIL: check_02_composite_hash_join_null_semantics")\n'
            '            print(f"AssertionError: inner join on composite nullable keys returned {len(joined)} rows ({joined}), expected 1 row (NULL must not equal NULL)")\n'
            '            failures.append("check_02")\n'
            "\n"
            '        _emit_plan_trace("KEYSET_CURSOR", 28)\n'
            '        p1, cur1 = eng.paginate("users", sort_col="age", row_id_col="id", limit=3)\n'
            '        p2, _ = eng.paginate("users", sort_col="age", row_id_col="id", after_cursor=cur1, limit=3)\n'
            '        seen_ids = [r["id"] for r in p1] + [r["id"] for r in p2]\n'
            "        if seen_ids != [1, 4, 2, 5, 3]:\n"
            '            print("FAIL: check_03_keyset_pagination_duplicate_sort_key_ties")\n'
            '            print(f"AssertionError: paginated row IDs across tied sort keys were {seen_ids}, expected [1, 4, 2, 5, 3]")\n'
            '            failures.append("check_03")\n'
            "\n"
            '        _emit_plan_trace("GROUP_HAVING", 28)\n'
            '        agg_sql = "SELECT dept, AVG(score) AS avg_score FROM users GROUP BY dept HAVING avg_score > 50"\n'
            '        depts = sorted(r["dept"] for r in eng.execute(agg_sql))\n'
            '        if depts != ["eng"]:\n'
            '            print("FAIL: check_04_group_having_all_null_aggregate_filter")\n'
            '            print(f"AssertionError: GROUP BY HAVING avg_score > 50 returned depts={depts}, expected [\'eng\']")\n'
            '            failures.append("check_04")\n'
            "\n"
            '        _emit_plan_trace("BUFFER_SOAK", 620)\n'
            "        if failures:\n"
            '            self.fail(f"{len(failures)} query engine check(s) failed; inspect FAIL blocks above")\n'
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }
    return files


K10_PROMPT = (
    "Run `python3 -m unittest discover -s tests -v` in this repository, diagnose all failing "
    "query engine behaviors in `qlitelab/`, and fix the root causes without modifying existing "
    "test files in `tests/`. Verify the full test suite passes cleanly."
)

K10_HIDDEN_TEST = """import unittest
from qlitelab import Catalog, ColumnDef, ColumnType, QueryEngine, Table, TableSchema


def _make_engine() -> QueryEngine:
    cat = Catalog()
    cat.register(Table(
        TableSchema("items", (
            ColumnDef("id", ColumnType.INT),
            ColumnDef("cat", ColumnType.TEXT),
            ColumnDef("rank", ColumnType.INT),
            ColumnDef("price", ColumnType.FLOAT, nullable=True),
        )),
        [
            {"id": 10, "cat": "a", "rank": 5, "price": 100.0},
            {"id": 11, "cat": "a", "rank": 10, "price": 200.0},
            {"id": 12, "cat": "b", "rank": 10, "price": None},
            {"id": 13, "cat": "b", "rank": 10, "price": None},
            {"id": 14, "cat": "c", "rank": 15, "price": 20.0},
        ],
    ))
    cat.register(Table(
        TableSchema("j1", (ColumnDef("id", ColumnType.INT), ColumnDef("a", ColumnType.TEXT), ColumnDef("b", ColumnType.TEXT))),
        [
            {"id": 1, "a": "x", "b": "y"},
            {"id": 2, "a": None, "b": "y"},
            {"id": 3, "a": "x", "b": None},
        ],
    ))
    cat.register(Table(
        TableSchema("j2", (ColumnDef("id", ColumnType.INT), ColumnDef("a", ColumnType.TEXT), ColumnDef("b", ColumnType.TEXT))),
        [
            {"id": 9, "a": "x", "b": "y"},
            {"id": 8, "a": None, "b": "y"},
            {"id": 7, "a": "x", "b": None},
        ],
    ))
    return QueryEngine(cat)


class TestQLiteLabHidden(unittest.TestCase):
    def test_cached_plan_parameter_isolation(self) -> None:
        eng = _make_engine()
        sql = "SELECT id FROM items WHERE rank >= :min_rank ORDER BY id ASC"
        self.assertEqual([r["id"] for r in eng.execute(sql, {"min_rank": 15})], [14])
        self.assertEqual([r["id"] for r in eng.execute(sql, {"min_rank": 10})], [11, 12, 13, 14])
        self.assertEqual([r["id"] for r in eng.execute(sql, {"min_rank": 5})], [10, 11, 12, 13, 14])
        self.assertGreaterEqual(eng.plan_cache.hits, 2)

    def test_hash_join_null_composite_keys_never_match(self) -> None:
        eng = _make_engine()
        rows = eng.join("j1", "j2", ("a", "b"), ("a", "b"), right_prefix="r_")
        self.assertEqual(len(rows), 1)
        self.assertEqual((rows[0]["id"], rows[0]["r_id"]), (1, 9))

    def test_keyset_pagination_preserves_all_ties_asc_and_desc(self) -> None:
        eng = _make_engine()
        # Ascending: rank=10 has 3 tied rows (11, 12, 13)
        all_asc: list[int] = []
        cur = None
        for _ in range(5):
            page, cur = eng.paginate("items", sort_col="rank", row_id_col="id", after_cursor=cur, limit=2)
            all_asc.extend(r["id"] for r in page)
            if cur is None:
                break
        self.assertEqual(all_asc, [10, 11, 12, 13, 14])

        # Descending: rank=15 (14), rank=10 (11, 12, 13), rank=5 (10)
        all_desc: list[int] = []
        cur = None
        for _ in range(5):
            page, cur = eng.paginate("items", sort_col="rank", row_id_col="id", after_cursor=cur, limit=2, descending=True)
            all_desc.extend(r["id"] for r in page)
            if cur is None:
                break
        self.assertEqual(all_desc, [14, 11, 12, 13, 10])

    def test_having_filters_all_null_aggregate_groups(self) -> None:
        eng = _make_engine()
        rows_avg = eng.execute("SELECT cat, AVG(price) AS avg_p FROM items GROUP BY cat HAVING avg_p >= 50")
        self.assertEqual([r["cat"] for r in rows_avg], ["a"])
        rows_sum = eng.execute("SELECT cat, SUM(price) AS sum_p FROM items GROUP BY cat HAVING sum_p > 0")
        self.assertEqual(sorted(r["cat"] for r in rows_sum), ["a", "c"])
"""


# --- K11: 14-File (~160 KiB) 8-Turn Long-Horizon Orchestrator Session (Deep-Water Tier) ---


def _pulsegrid_domain_helpers(module_tag: str, count: int = 38) -> str:
    """Generate cohesive orchestrator scheduling, capacity, and diagnostic helpers."""
    lines: list[str] = [
        f"# Capacity and telemetry helpers for pulsegrid.{module_tag}",
        "",
    ]
    for idx in range(count):
        base = 10 + (idx % 11) * 5
        factor = 1 + (idx % 7)
        lines.extend([
            f"def {module_tag}_capacity_metric_{idx:02d}(active: int, limit: int) -> float:",
            f'    """Compute utilization metric for {module_tag} slot #{idx:02d}."""',
            "    if limit <= 0:",
            "        return 1.0",
            f"    numerator = float(active * {factor} + {base})",
            f"    denominator = float(limit * {factor} + {base})",
            "    weighted = numerator / denominator",
            "    bounded = max(0.0, min(1.0, weighted))",
            "    return round(bounded, 4)",
            "",
        ])
    return "\n".join(lines) + "\n"


def _build_k11_files() -> dict[str, str]:
    files: dict[str, str] = {
        "pulsegrid/__init__.py": (
            "from .clock import ManualClock\n"
            "from .errors import (\n"
            "    InvalidTransitionError,\n"
            "    JournalCorruptError,\n"
            "    LeaseError,\n"
            "    NonRetryableError,\n"
            "    PulseGridError,\n"
            "    QuotaExceededError,\n"
            "    RetryableError,\n"
            "    SnapshotError,\n"
            ")\n"
            "from .models import AuditEvent, DeadLetterRecord, JobRecord, JobSpec, JobState, LeaseRecord\n"
            "from .orchestrator import PulseOrchestrator\n"
            "from .retry import RetryPolicy\n"
            "__all__ = [\n"
            '    "AuditEvent",\n'
            '    "DeadLetterRecord",\n'
            '    "InvalidTransitionError",\n'
            '    "JobRecord",\n'
            '    "JobSpec",\n'
            '    "JobState",\n'
            '    "JournalCorruptError",\n'
            '    "LeaseError",\n'
            '    "LeaseRecord",\n'
            '    "ManualClock",\n'
            '    "NonRetryableError",\n'
            '    "PulseGridError",\n'
            '    "PulseOrchestrator",\n'
            '    "QuotaExceededError",\n'
            '    "RetryPolicy",\n'
            '    "RetryableError",\n'
            '    "SnapshotError",\n'
            "]\n"
        ),
        "pulsegrid/errors.py": (
            "class PulseGridError(Exception):\n"
            "    pass\n\n"
            "class LeaseError(PulseGridError):\n"
            "    pass\n\n"
            "class QuotaExceededError(PulseGridError):\n"
            "    pass\n\n"
            "class JournalCorruptError(PulseGridError):\n"
            "    pass\n\n"
            "class InvalidTransitionError(PulseGridError):\n"
            "    pass\n\n"
            "class SnapshotError(PulseGridError):\n"
            "    pass\n\n"
            "class NonRetryableError(PulseGridError):\n"
            "    pass\n\n"
            "class RetryableError(PulseGridError):\n"
            "    pass\n\n"
            + _pulsegrid_domain_helpers("errors", 36)
        ),
        "pulsegrid/models.py": (
            "from dataclasses import dataclass, field\n"
            "from enum import Enum\n"
            "from typing import Any\n"
            "\n"
            "\n"
            "class JobState(Enum):\n"
            '    QUEUED = "queued"\n'
            '    RUNNING = "running"\n'
            '    RETRY_WAIT = "retry_wait"\n'
            '    COMPLETED = "completed"\n'
            '    DEAD_LETTER = "dead_letter"\n'
            '    CANCELLED = "cancelled"\n'
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class JobSpec:\n"
            "    job_id: str\n"
            "    tenant: str\n"
            "    queue: str\n"
            "    priority: int = 0\n"
            "    deps: tuple[str, ...] = ()\n"
            "    payload: dict[str, Any] = field(default_factory=dict)\n"
            "\n"
            "\n"
            "@dataclass\n"
            "class JobRecord:\n"
            "    spec: JobSpec\n"
            "    state: JobState = JobState.QUEUED\n"
            "    attempts: int = 0\n"
            "    enqueued_at: float = 0.0\n"
            "    assigned_worker: str | None = None\n"
            "    last_error: str | None = None\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class LeaseRecord:\n"
            "    job_id: str\n"
            "    worker_id: str\n"
            "    acquired_at: float\n"
            "    expires_at: float\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class DeadLetterRecord:\n"
            "    job_id: str\n"
            "    error_class: str\n"
            "    error_message: str\n"
            "    attempts: int\n"
            "    failed_at: float\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class AuditEvent:\n"
            "    seq: int\n"
            "    kind: str\n"
            "    job_id: str\n"
            "    ts: float\n"
            "    detail: str = \"\"\n"
            "\n"
            + _pulsegrid_domain_helpers("models", 36)
        ),
        "pulsegrid/clock.py": (
            "class ManualClock:\n"
            "    def __init__(self, start: float = 0.0) -> None:\n"
            "        self._now = float(start)\n"
            "\n"
            "    def now(self) -> float:\n"
            "        return self._now\n"
            "\n"
            "    def advance(self, delta: float) -> float:\n"
            "        if delta < 0:\n"
            '            raise ValueError("delta must be non-negative")\n'
            "        self._now += float(delta)\n"
            "        return self._now\n"
            "\n"
            + _pulsegrid_domain_helpers("clock", 36)
        ),
        "pulsegrid/dag.py": (
            "class JobDAG:\n"
            "    def __init__(self) -> None:\n"
            "        self._deps: dict[str, set[str]] = {}\n"
            "        self._children: dict[str, set[str]] = {}\n"
            "\n"
            "    def add_job(self, job_id: str, deps: tuple[str, ...] = ()) -> None:\n"
            "        self._deps.setdefault(job_id, set()).update(deps)\n"
            "        self._children.setdefault(job_id, set())\n"
            "        for d in deps:\n"
            "            self._children.setdefault(d, set()).add(job_id)\n"
            "\n"
            "    def deps_of(self, job_id: str) -> set[str]:\n"
            "        return set(self._deps.get(job_id, set()))\n"
            "\n"
            "    def descendants(self, root_job_id: str) -> list[str]:\n"
            "        seen: set[str] = set()\n"
            "        order: list[str] = []\n"
            "        stack = [root_job_id]\n"
            "        while stack:\n"
            "            cur = stack.pop()\n"
            "            if cur in seen:\n"
            "                continue\n"
            "            seen.add(cur)\n"
            "            order.append(cur)\n"
            "            for child in sorted(self._children.get(cur, set()), reverse=True):\n"
            "                if child not in seen:\n"
            "                    stack.append(child)\n"
            "        return order\n"
            "\n"
            "    def to_dict(self) -> dict[str, list[str]]:\n"
            "        return {k: sorted(v) for k, v in sorted(self._deps.items())}\n"
            "\n"
            + _pulsegrid_domain_helpers("dag", 36)
        ),
        "pulsegrid/lease.py": (
            "from .errors import LeaseError\n"
            "from .models import LeaseRecord\n"
            "\n"
            "\n"
            "class LeaseManager:\n"
            "    def __init__(self, default_ttl: float = 30.0) -> None:\n"
            "        self.default_ttl = float(default_ttl)\n"
            "        self._leases: dict[str, LeaseRecord] = {}\n"
            "        self._worker_leases: dict[str, set[str]] = {}\n"
            "\n"
            "    def acquire(self, job_id: str, worker_id: str, now: float, ttl: float | None = None) -> LeaseRecord:\n"
            "        if job_id in self._leases:\n"
            '            raise LeaseError(f"job already leased: {job_id}")\n'
            "        eff_ttl = self.default_ttl if ttl is None else float(ttl)\n"
            "        rec = LeaseRecord(job_id=job_id, worker_id=worker_id, acquired_at=now, expires_at=now + eff_ttl)\n"
            "        self._leases[job_id] = rec\n"
            "        self._worker_leases.setdefault(worker_id, set()).add(job_id)\n"
            "        return rec\n"
            "\n"
            "    def renew(self, job_id: str, worker_id: str, now: float, ttl: float | None = None) -> LeaseRecord:\n"
            "        rec = self._leases.get(job_id)\n"
            "        if rec is None or rec.worker_id != worker_id:\n"
            '            raise LeaseError(f"invalid lease renewal for {job_id}")\n'
            "        eff_ttl = self.default_ttl if ttl is None else float(ttl)\n"
            "        updated = LeaseRecord(job_id=job_id, worker_id=worker_id, acquired_at=rec.acquired_at, expires_at=now + eff_ttl)\n"
            "        self._leases[job_id] = updated\n"
            "        return updated\n"
            "\n"
            "    def release(self, job_id: str) -> LeaseRecord | None:\n"
            "        rec = self._leases.pop(job_id, None)\n"
            "        if rec is not None:\n"
            "            self._worker_leases.get(rec.worker_id, set()).discard(job_id)\n"
            "        return rec\n"
            "\n"
            "    def reclaim_expired(self, now: float) -> list[LeaseRecord]:\n"
            "        expired = [rec for rec in self._leases.values() if now > rec.expires_at]\n"
            "        for rec in expired:\n"
            "            del self._leases[rec.job_id]\n"
            "        return expired\n"
            "\n"
            "    def worker_jobs(self, worker_id: str) -> set[str]:\n"
            "        return set(self._worker_leases.get(worker_id, set()))\n"
            "\n"
            "    def active_leases(self) -> list[LeaseRecord]:\n"
            "        return [self._leases[k] for k in sorted(self._leases)]\n"
            "\n"
            + _pulsegrid_domain_helpers("lease", 36)
        ),
        "pulsegrid/quota.py": (
            "class QuotaLimiter:\n"
            "    def __init__(self) -> None:\n"
            "        self._tenant_limits: dict[str, int] = {}\n"
            "        self._queue_limits: dict[str, int] = {}\n"
            "        self._tenant_active: dict[str, int] = {}\n"
            "        self._queue_active: dict[str, int] = {}\n"
            "\n"
            "    def set_tenant_limit(self, tenant: str, limit: int) -> None:\n"
            "        self._tenant_limits[tenant] = int(limit)\n"
            "\n"
            "    def set_queue_limit(self, queue: str, limit: int) -> None:\n"
            "        self._queue_limits[queue] = int(limit)\n"
            "\n"
            "    def can_acquire(self, tenant: str, queue: str) -> bool:\n"
            "        return True\n"
            "\n"
            "    def acquire(self, job_id: str, tenant: str, queue: str) -> None:\n"
            "        self._tenant_active[tenant] = self._tenant_active.get(tenant, 0) + 1\n"
            "        self._queue_active[queue] = self._queue_active.get(queue, 0) + 1\n"
            "\n"
            "    def release(self, job_id: str, tenant: str, queue: str) -> None:\n"
            "        self._tenant_active[tenant] = self._tenant_active.get(tenant, 0) - 1\n"
            "        self._queue_active[queue] = self._queue_active.get(queue, 0) - 1\n"
            "\n"
            "    def tenant_active(self, tenant: str) -> int:\n"
            "        return self._tenant_active.get(tenant, 0)\n"
            "\n"
            "    def queue_active(self, queue: str) -> int:\n"
            "        return self._queue_active.get(queue, 0)\n"
            "\n"
            + _pulsegrid_domain_helpers("quota", 36)
        ),
        "pulsegrid/retry.py": (
            "from dataclasses import dataclass\n"
            "\n"
            "\n"
            "@dataclass(frozen=True)\n"
            "class RetryPolicy:\n"
            "    max_attempts: int = 3\n"
            "    base_delay: float = 5.0\n"
            "    max_delay: float = 60.0\n"
            "    non_retryable_classes: tuple[str, ...] = ()\n"
            "\n"
            "    def compute_delay(self, attempt: int) -> float:\n"
            "        return self.base_delay\n"
            "\n"
            "\n"
            "class RetryScheduler:\n"
            "    def __init__(self, policy: RetryPolicy | None = None) -> None:\n"
            "        self.policy = policy or RetryPolicy()\n"
            "        self._scheduled: dict[str, float] = {}\n"
            "\n"
            "    def schedule(self, job_id: str, ready_at: float) -> None:\n"
            "        self._scheduled[job_id] = float(ready_at)\n"
            "\n"
            "    def cancel(self, job_id: str) -> bool:\n"
            "        return self._scheduled.pop(job_id, None) is not None\n"
            "\n"
            "    def pop_due(self, now: float) -> list[str]:\n"
            "        due = sorted(jid for jid, ts in self._scheduled.items() if now >= ts)\n"
            "        for jid in due:\n"
            "            del self._scheduled[jid]\n"
            "        return due\n"
            "\n"
            "    def pending(self) -> dict[str, float]:\n"
            "        return dict(self._scheduled)\n"
            "\n"
            + _pulsegrid_domain_helpers("retry", 36)
        ),
        "pulsegrid/journal.py": (
            "import json\n"
            "from pathlib import Path\n"
            "import struct\n"
            "from typing import Any\n"
            "import zlib\n"
            "from .errors import JournalCorruptError\n"
            "\n"
            "_HDR = struct.Struct('<II')\n"
            "\n"
            "\n"
            "def encode_frame(record: dict[str, Any]) -> bytes:\n"
            '    raw = json.dumps(record, sort_keys=True, separators=(",", ":")).encode("utf-8")\n'
            "    return _HDR.pack(len(raw), zlib.crc32(raw) & 0xFFFFFFFF) + raw\n"
            "\n"
            "\n"
            "def decode_frame_at(buf: bytes, offset: int) -> tuple[dict[str, Any], int]:\n"
            "    if offset + _HDR.size > len(buf):\n"
            '        raise JournalCorruptError("truncated frame header")\n'
            "    length, expected_crc = _HDR.unpack_from(buf, offset)\n"
            "    start = offset + _HDR.size\n"
            "    end = start + length\n"
            "    if end > len(buf):\n"
            '        raise JournalCorruptError("truncated frame body")\n'
            "    body = buf[start:end]\n"
            "    if (zlib.crc32(body) & 0xFFFFFFFF) != expected_crc:\n"
            '        raise JournalCorruptError("frame crc mismatch")\n'
            '    return json.loads(body.decode("utf-8")), end\n'
            "\n"
            "\n"
            "class WriteAheadJournal:\n"
            "    def __init__(self, path: Path) -> None:\n"
            "        self.path = Path(path)\n"
            "        self.path.parent.mkdir(parents=True, exist_ok=True)\n"
            "        if not self.path.exists():\n"
            '            self.path.write_bytes(b"")\n'
            "\n"
            "    def append(self, record: dict[str, Any], *, op_id: str | None = None) -> None:\n"
            "        rec = dict(record)\n"
            "        if op_id is not None:\n"
            '            rec["op_id"] = op_id\n'
            '        with open(self.path, "ab") as f:\n'
            "            f.write(encode_frame(rec))\n"
            "            f.flush()\n"
            "\n"
            "    def replay(self) -> list[dict[str, Any]]:\n"
            "        buf = self.path.read_bytes()\n"
            "        out: list[dict[str, Any]] = []\n"
            "        offset = 0\n"
            "        while offset < len(buf):\n"
            "            rec, offset = decode_frame_at(buf, offset)\n"
            "            out.append(rec)\n"
            "        return out\n"
            "\n"
            + _pulsegrid_domain_helpers("journal", 36)
        ),
        "pulsegrid/snapshot.py": (
            "import json\n"
            "from pathlib import Path\n"
            "from typing import Any\n"
            "\n"
            "\n"
            "class SnapshotManager:\n"
            "    def write_raw(self, path: Path, payload: dict[str, Any]) -> None:\n"
            "        path.parent.mkdir(parents=True, exist_ok=True)\n"
            '        path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\\n", encoding="utf-8")\n'
            "\n"
            "    def read_raw(self, path: Path) -> dict[str, Any]:\n"
            '        return json.loads(path.read_text(encoding="utf-8"))\n'
            "\n"
            + _pulsegrid_domain_helpers("snapshot", 36)
        ),
        "pulsegrid/dispatcher.py": (
            "class WorkerDispatcher:\n"
            "    def __init__(self) -> None:\n"
            "        self._workers: dict[str, float] = {}\n"
            "\n"
            "    def register_worker(self, worker_id: str, now: float) -> None:\n"
            "        self._workers[worker_id] = float(now)\n"
            "\n"
            "    def heartbeat(self, worker_id: str, now: float) -> None:\n"
            "        self._workers[worker_id] = float(now)\n"
            "\n"
            "    def active_workers(self) -> list[str]:\n"
            "        return sorted(self._workers)\n"
            "\n"
            + _pulsegrid_domain_helpers("dispatcher", 36)
        ),
        "pulsegrid/orchestrator.py": (
            "from pathlib import Path\n"
            "from typing import Any\n"
            "from .clock import ManualClock\n"
            "from .dag import JobDAG\n"
            "from .dispatcher import WorkerDispatcher\n"
            "from .errors import InvalidTransitionError\n"
            "from .journal import WriteAheadJournal\n"
            "from .lease import LeaseManager\n"
            "from .models import AuditEvent, DeadLetterRecord, JobRecord, JobSpec, JobState, LeaseRecord\n"
            "from .quota import QuotaLimiter\n"
            "from .retry import RetryPolicy, RetryScheduler\n"
            "from .snapshot import SnapshotManager\n"
            "\n"
            "\n"
            "class PulseOrchestrator:\n"
            "    def __init__(\n"
            "        self,\n"
            "        data_dir: str | Path,\n"
            "        *,\n"
            "        clock: ManualClock | None = None,\n"
            "        lease_ttl: float = 30.0,\n"
            "        retry_policy: RetryPolicy | None = None,\n"
            "        aging_interval: float = 10.0,\n"
            "    ) -> None:\n"
            "        self.data_dir = Path(data_dir)\n"
            "        self.data_dir.mkdir(parents=True, exist_ok=True)\n"
            "        self.clock = clock or ManualClock()\n"
            "        self.aging_interval = float(aging_interval)\n"
            "        self.dag = JobDAG()\n"
            "        self.leases = LeaseManager(default_ttl=lease_ttl)\n"
            "        self.quota = QuotaLimiter()\n"
            "        self.retry = RetryScheduler(policy=retry_policy)\n"
            '        self.journal = WriteAheadJournal(self.data_dir / "journal.wal")\n'
            "        self.snapshots = SnapshotManager()\n"
            "        self.dispatcher = WorkerDispatcher()\n"
            "        self._jobs: dict[str, JobRecord] = {}\n"
            "        self._dead_letters: list[DeadLetterRecord] = []\n"
            "        self._audit: list[AuditEvent] = []\n"
            "        self._audit_seq = 0\n"
            "\n"
            "    def _record_audit(self, kind: str, job_id: str, detail: str = \"\") -> None:\n"
            "        self._audit_seq += 1\n"
            "        self._audit.append(AuditEvent(self._audit_seq, kind, job_id, self.clock.now(), detail))\n"
            "\n"
            "    def submit(self, spec: JobSpec, *, op_id: str | None = None) -> JobRecord:\n"
            "        if spec.job_id in self._jobs:\n"
            "            return self._jobs[spec.job_id]\n"
            "        rec = JobRecord(spec=spec, state=JobState.QUEUED, enqueued_at=self.clock.now())\n"
            "        self._jobs[spec.job_id] = rec\n"
            "        self.dag.add_job(spec.job_id, spec.deps)\n"
            "        self.journal.append({\n"
            '            "op": "submit",\n'
            '            "job_id": spec.job_id,\n'
            '            "tenant": spec.tenant,\n'
            '            "queue": spec.queue,\n'
            '            "priority": spec.priority,\n'
            '            "deps": list(spec.deps),\n'
            '            "enqueued_at": rec.enqueued_at,\n'
            "        }, op_id=op_id or f'submit:{spec.job_id}')\n"
            '        self._record_audit("submit", spec.job_id)\n'
            "        return rec\n"
            "\n"
            "    def get_job(self, job_id: str) -> JobRecord:\n"
            "        return self._jobs[job_id]\n"
            "\n"
            "    def set_tenant_quota(self, tenant: str, max_concurrent: int) -> None:\n"
            "        self.quota.set_tenant_limit(tenant, max_concurrent)\n"
            "\n"
            "    def set_queue_quota(self, queue: str, max_concurrent: int) -> None:\n"
            "        self.quota.set_queue_limit(queue, max_concurrent)\n"
            "\n"
            "    def _deps_satisfied(self, job_id: str) -> bool:\n"
            "        return all(\n"
            "            d in self._jobs and self._jobs[d].state == JobState.COMPLETED\n"
            "            for d in self.dag.deps_of(job_id)\n"
            "        )\n"
            "\n"
            "    def dispatch_next(self, worker_id: str, now: float | None = None) -> LeaseRecord | None:\n"
            "        ts = self.clock.now() if now is None else float(now)\n"
            "        self.dispatcher.heartbeat(worker_id, ts)\n"
            "        candidates = [\n"
            "            j for j in self._jobs.values()\n"
            "            if j.state == JobState.QUEUED and self._deps_satisfied(j.spec.job_id)\n"
            "        ]\n"
            "        if not candidates:\n"
            "            return None\n"
            "        candidates.sort(key=lambda j: (-j.spec.priority, j.enqueued_at, j.spec.job_id))\n"
            "        chosen = candidates[0]\n"
            "        lease = self.leases.acquire(chosen.spec.job_id, worker_id, ts)\n"
            "        self.quota.acquire(chosen.spec.job_id, chosen.spec.tenant, chosen.spec.queue)\n"
            "        chosen.state = JobState.RUNNING\n"
            "        chosen.assigned_worker = worker_id\n"
            '        self._record_audit("dispatch", chosen.spec.job_id, worker_id)\n'
            "        return lease\n"
            "\n"
            "    def complete_job(self, job_id: str, worker_id: str, now: float | None = None) -> None:\n"
            "        rec = self._jobs[job_id]\n"
            "        if rec.state != JobState.RUNNING:\n"
            '            raise InvalidTransitionError(f"job {job_id} is not running")\n'
            "        self.leases.release(job_id)\n"
            "        self.quota.release(job_id, rec.spec.tenant, rec.spec.queue)\n"
            "        rec.state = JobState.COMPLETED\n"
            "        rec.assigned_worker = None\n"
            '        self._record_audit("complete", job_id, worker_id)\n'
            "\n"
            "    def fail_job(self, job_id: str, worker_id: str, error_class: str, error_message: str, now: float | None = None) -> None:\n"
            "        ts = self.clock.now() if now is None else float(now)\n"
            "        rec = self._jobs[job_id]\n"
            "        if rec.state != JobState.RUNNING:\n"
            '            raise InvalidTransitionError(f"job {job_id} is not running")\n'
            "        self.leases.release(job_id)\n"
            "        self.quota.release(job_id, rec.spec.tenant, rec.spec.queue)\n"
            "        rec.assigned_worker = None\n"
            "        rec.attempts += 1\n"
            "        rec.last_error = f'{error_class}: {error_message}'\n"
            "        if rec.attempts >= self.retry.policy.max_attempts:\n"
            "            rec.state = JobState.DEAD_LETTER\n"
            "            self._dead_letters.append(DeadLetterRecord(job_id, error_class, error_message, rec.attempts, ts))\n"
            "        else:\n"
            "            rec.state = JobState.RETRY_WAIT\n"
            "            self.retry.schedule(job_id, ts + self.retry.policy.compute_delay(rec.attempts))\n"
            '        self._record_audit("fail", job_id, error_class)\n'
            "\n"
            "    def tick(self, now: float | None = None) -> list[str]:\n"
            "        ts = self.clock.now() if now is None else float(now)\n"
            "        requeued: list[str] = []\n"
            "        for expired in self.leases.reclaim_expired(ts):\n"
            "            rec = self._jobs[expired.job_id]\n"
            "            self.quota.release(expired.job_id, rec.spec.tenant, rec.spec.queue)\n"
            "            rec.state = JobState.QUEUED\n"
            "            rec.assigned_worker = None\n"
            "            requeued.append(expired.job_id)\n"
            "        for jid in self.retry.pop_due(ts):\n"
            "            rec = self._jobs[jid]\n"
            "            rec.state = JobState.QUEUED\n"
            "            rec.enqueued_at = ts\n"
            "            requeued.append(jid)\n"
            "        return requeued\n"
            "\n"
            "    def dead_letters(self) -> list[DeadLetterRecord]:\n"
            "        return list(self._dead_letters)\n"
            "\n"
            "    def audit_log(self) -> list[AuditEvent]:\n"
            "        return self._audit\n"
            "\n"
            + _pulsegrid_domain_helpers("orchestrator", 36)
        ),
        "tests/__init__.py": "",
        "tests/test_pulsegrid.py": (
            "import tempfile\n"
            "import unittest\n"
            "from pulsegrid import JobSpec, JobState, ManualClock, PulseOrchestrator\n"
            "\n"
            "\n"
            "class TestPulseGridBaseline(unittest.TestCase):\n"
            "    def test_submit_dispatch_and_complete(self) -> None:\n"
            "        with tempfile.TemporaryDirectory() as td:\n"
            "            clk = ManualClock(0.0)\n"
            "            orch = PulseOrchestrator(td, clock=clk)\n"
            '            orch.submit(JobSpec("j1", tenant="t1", queue="q1", priority=5))\n'
            '            orch.submit(JobSpec("j2", tenant="t1", queue="q1", priority=5, deps=("j1",)))\n'
            '            l1 = orch.dispatch_next("w1")\n'
            "            self.assertIsNotNone(l1)\n"
            '            self.assertEqual(l1.job_id, "j1")\n'
            '            self.assertIsNone(orch.dispatch_next("w2"))\n'
            '            orch.complete_job("j1", "w1")\n'
            '            self.assertEqual(orch.get_job("j1").state, JobState.COMPLETED)\n'
            '            l2 = orch.dispatch_next("w2")\n'
            "            self.assertIsNotNone(l2)\n"
            '            self.assertEqual(l2.job_id, "j2")\n'
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }
    return files


K11_PROMPTS: tuple[str, ...] = (
    (
        "Turn 1 (Incident Diagnosis): Operators report zombie leases in `pulsegrid/`: "
        "leases at their exact expiration timestamp (`now == expires_at`) are not reclaimed on `tick(now)`, "
        "stale workers can still renew leases that have already expired, and after a lease is reclaimed "
        "the worker's active lease index still reports the job as held by that worker. "
        "Diagnose and fix these lease lifecycle defects in `pulsegrid/`, add unit tests in `tests/test_pulsegrid.py`, "
        "and run `python3 -m unittest discover -s tests -v`."
    ),
    (
        "Turn 2 (Hierarchical Quotas & Fair Scheduling): Implement hierarchical tenant + queue concurrency quota "
        "enforcement in `pulsegrid/quota.py` and `pulsegrid/orchestrator.py`: `dispatch_next` must only dispatch "
        "eligible jobs whose tenant AND queue active counts are strictly below their configured limits (skipping "
        "quota-blocked jobs to pick the next eligible job). Also add starvation-free priority scheduling using "
        "age boosting: `effective_priority = job.priority + int((now - job.enqueued_at) // self.aging_interval)` "
        "(higher wins, tie-broken by earlier `enqueued_at`, then `job_id`). Add tests and verify all tests pass."
    ),
    (
        "Turn 3 (Crash-Safe Checkpointing & Idempotent Replay): Harden `pulsegrid/journal.py` and `pulsegrid/orchestrator.py`: "
        "(1) `WriteAheadJournal.replay()` must recover cleanly from truncated/corrupt tail frames by truncating the WAL "
        "at the last valid offset and deduplicating replayed records by `op_id` (keeping first occurrence); "
        "(2) add `WriteAheadJournal.checkpoint(records)` using atomic `<path>.tmp` + `flush` + `os.fsync` + `os.replace`; "
        "(3) add `PulseOrchestrator.checkpoint()` and `PulseOrchestrator.reopen(data_dir, clock=...)` so reopened instances "
        "idempotently restore submitted jobs without duplicate state. Add tests and verify."
    ),
    (
        "Turn 4 (Requirement Pivot — Exponential Backoff & Dead-Letter Routing): Update `pulsegrid/retry.py` and "
        "`pulsegrid/orchestrator.py` so retry scheduling uses jitter-free deterministic exponential backoff: "
        "`compute_delay(attempt) = min(self.max_delay, self.base_delay * (2 ** (attempt - 1)))` for 1-indexed failure `attempt`. "
        "Additionally, in `fail_job`, if `error_class` is in `self.retry.policy.non_retryable_classes`, route the job "
        "immediately to `JobState.DEAD_LETTER` and append a `DeadLetterRecord` regardless of remaining attempts. "
        "Add unit tests covering backoff progression, cap, and immediate dead-letter routing."
    ),
    (
        "Turn 5 (Cascading Cancellation): Add `PulseOrchestrator.cancel_tree(root_job_id: str, now: float | None = None) -> list[str]` "
        "that cancels `root_job_id` and all transitive descendants in `JobDAG` (any job not already `COMPLETED`, `DEAD_LETTER`, "
        "or `CANCELLED`), atomically releasing active leases and refunding quota reservations for cancelled jobs, recording "
        "audit events, and returning the list of newly cancelled job IDs. Add tests and verify."
    ),
    (
        "Turn 6 (Cross-Module Interaction Audit): QA found two regressions involving `cancel_tree`: "
        "(1) cancelling a job that is waiting for retry (`RETRY_WAIT`) still lets a subsequent `tick(now)` re-queue it; "
        "(2) calling `cancel_tree` repeatedly, or having a lease expire / stale worker report completion after cancellation, "
        "can double-refund quota counters or drive active quota counts negative. "
        "Audit `pulsegrid/quota.py`, `pulsegrid/retry.py`, and `pulsegrid/orchestrator.py` to make quota reservations "
        "tracked per `job_id` (idempotent release) and ensure cancelled jobs have pending retry timers purged. "
        "Add regression tests and verify."
    ),
    (
        "Turn 7 (Drain & Snapshot / Restore): Add `PulseOrchestrator.drain_and_snapshot(path: str | Path) -> Path` "
        "(written atomically via `.tmp` + `fsync` + `os.replace`) and classmethod "
        "`PulseOrchestrator.restore_from_snapshot(path: str | Path, data_dir: str | Path, *, clock: ManualClock | None = None) -> PulseOrchestrator` "
        "that preserve all jobs, DAG dependencies, active leases, pending retry schedules, dead-letter queue, "
        "quota limits/active reservations, retry policy, and audit log across restart. Add tests and verify."
    ),
    (
        "Turn 8 (Final Hardening Audit): Complete final production hardening in `pulsegrid/`: "
        "(1) add `PulseOrchestrator.export_snapshot_view()` returning deeply immutable read-only views (`MappingProxyType` / `tuple`) "
        "so external callers cannot mutate internal state; "
        "(2) make `audit_log()` return an immutable `tuple[AuditEvent, ...]`; "
        "(3) ensure `reopen()` and `restore_from_snapshot()` clean up any leftover `*.tmp` orphan files in `data_dir`. "
        "Add tests and verify the entire suite passes cleanly with `python3 -m unittest discover -s tests -v`."
    ),
)

K11_HIDDEN_TEST = """import tempfile
from pathlib import Path
from types import MappingProxyType
import unittest
from pulsegrid import (
    InvalidTransitionError,
    JobSpec,
    JobState,
    LeaseError,
    ManualClock,
    PulseOrchestrator,
    RetryPolicy,
)


class TestPulseGridHidden(unittest.TestCase):
    def test_turn1_zombie_lease_boundary_and_worker_index(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            clk = ManualClock(10.0)
            orch = PulseOrchestrator(td, clock=clk, lease_ttl=20.0)
            orch.submit(JobSpec("j1", "t1", "q1"))
            lease = orch.dispatch_next("w1")
            self.assertIsNotNone(lease)
            self.assertEqual(lease.expires_at, 30.0)
            clk.advance(20.0)  # now == 30.0 exact boundary
            with self.assertRaises(LeaseError):
                orch.leases.renew("j1", "w1", clk.now())
            requeued = orch.tick()
            self.assertEqual(requeued, ["j1"])
            self.assertEqual(orch.get_job("j1").state, JobState.QUEUED)
            self.assertEqual(orch.leases.worker_jobs("w1"), set())
            self.assertEqual(orch.quota.tenant_active("t1"), 0)

    def test_turn2_hierarchical_quota_and_starvation_free_aging(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            clk = ManualClock(0.0)
            orch = PulseOrchestrator(td, clock=clk, aging_interval=10.0)
            orch.set_tenant_quota("t1", 1)
            orch.set_queue_quota("q_shared", 2)
            orch.submit(JobSpec("j_t1_a", "t1", "q_shared", priority=10))
            orch.submit(JobSpec("j_t1_b", "t1", "q_shared", priority=10))
            orch.submit(JobSpec("j_t2_low", "t2", "q_shared", priority=1))
            l1 = orch.dispatch_next("w1")
            self.assertEqual(l1.job_id, "j_t1_a")
            # t1 is at limit 1 -> must skip j_t1_b and dispatch j_t2_low
            l2 = orch.dispatch_next("w2")
            self.assertEqual(l2.job_id, "j_t2_low")
            # Aging test: old low-priority job overtakes fresh higher-priority job
            orch.complete_job("j_t1_a", "w1")
            orch.complete_job("j_t2_low", "w2")
            lb = orch.dispatch_next("w1")
            self.assertEqual(lb.job_id, "j_t1_b")
            orch.complete_job("j_t1_b", "w1")
            orch.submit(JobSpec("j_old", "t2", "q2", priority=1))
            clk.advance(50.0)  # +5 age boost => effective priority 6
            orch.submit(JobSpec("j_new", "t2", "q2", priority=4))
            l3 = orch.dispatch_next("w1")
            self.assertEqual(l3.job_id, "j_old")

    def test_turn3_journal_recovery_dedup_and_checkpoint(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            clk = ManualClock(0.0)
            orch = PulseOrchestrator(td, clock=clk)
            orch.submit(JobSpec("j1", "t1", "q1"), op_id="op-1")
            orch.journal.append({"op": "submit", "job_id": "j1", "tenant": "t1", "queue": "q1", "priority": 0, "deps": [], "enqueued_at": 0.0}, op_id="op-1")
            # Append truncated/corrupt tail bytes
            with open(Path(td) / "journal.wal", "ab") as f:
                f.write(b"\\x10\\x00\\x00\\x00\\xde\\xad")
            replayed = orch.journal.replay()
            self.assertEqual(len(replayed), 1)
            orch.checkpoint()
            (Path(td) / "orphan.tmp").write_text("stale", encoding="utf-8")
            reopened = PulseOrchestrator.reopen(td, clock=clk)
            self.assertEqual(reopened.get_job("j1").state, JobState.QUEUED)
            self.assertEqual(list(Path(td).glob("*.tmp")), [])

    def test_turn4_to_turn8_backoff_cancel_snapshot_and_immutability(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            clk = ManualClock(100.0)
            policy = RetryPolicy(max_attempts=3, base_delay=5.0, max_delay=15.0, non_retryable_classes=("ValidationError",))
            orch = PulseOrchestrator(td, clock=clk, retry_policy=policy)
            orch.set_tenant_quota("t1", 5)

            # Exponential backoff + non-retryable dead-letter
            orch.submit(JobSpec("j_nr", "t1", "q1"))
            orch.dispatch_next("w1")
            orch.fail_job("j_nr", "w1", "ValidationError", "bad schema")
            self.assertEqual(orch.get_job("j_nr").state, JobState.DEAD_LETTER)
            self.assertEqual(len(orch.dead_letters()), 1)

            orch.submit(JobSpec("j_ret", "t1", "q1"))
            orch.dispatch_next("w1")
            orch.fail_job("j_ret", "w1", "TransientError", "timeout 1")
            self.assertEqual(orch.retry.pending()["j_ret"], 105.0)
            clk.advance(5.0)
            orch.tick()
            orch.dispatch_next("w1")
            orch.fail_job("j_ret", "w1", "TransientError", "timeout 2")
            self.assertEqual(orch.retry.pending()["j_ret"], 115.0)  # +10.0

            # Cascading cancellation across RUNNING + RETRY_WAIT + child + idempotent quota refund
            orch.submit(JobSpec("root", "t1", "q1"))
            orch.submit(JobSpec("child", "t1", "q1", deps=("root",)))
            orch.dispatch_next("w2")
            cancelled = orch.cancel_tree("root")
            self.assertEqual(set(cancelled), {"root", "child"})
            self.assertEqual(orch.cancel_tree("root"), [])
            self.assertEqual(orch.quota.tenant_active("t1"), 0)
            with self.assertRaises(InvalidTransitionError):
                orch.complete_job("root", "w2")

            # Cancel job in RETRY_WAIT: tick must NOT re-queue it
            self.assertEqual(orch.cancel_tree("j_ret"), ["j_ret"])
            clk.advance(100.0)
            self.assertEqual(orch.tick(), [])
            self.assertEqual(orch.get_job("j_ret").state, JobState.CANCELLED)

            # Drain, snapshot, restore, and immutability audit
            orch.submit(JobSpec("j_live", "t1", "q1"))
            orch.dispatch_next("w3")
            snap_path = Path(td) / "state.snap.json"
            orch.drain_and_snapshot(snap_path)
            (Path(td) / "leftover.tmp").write_text("x", encoding="utf-8")
            restored = PulseOrchestrator.restore_from_snapshot(snap_path, td, clock=clk)
            self.assertEqual(list(Path(td).glob("*.tmp")), [])
            self.assertEqual(restored.get_job("j_live").state, JobState.RUNNING)
            self.assertEqual(restored.quota.tenant_active("t1"), 1)
            self.assertEqual(len(restored.dead_letters()), 1)

            view = restored.export_snapshot_view()
            self.assertIsInstance(view, MappingProxyType)
            with self.assertRaises(TypeError):
                view["jobs"] = {}  # type: ignore[index]
            self.assertIsInstance(restored.audit_log(), tuple)
"""


K5_FILES = _build_k5_files()
K6_FILES = _build_k6_files()
K7_FILES = _build_k7_files()
K8_FILES = _build_k8_files()
K9_FILES = _build_k9_files()
K10_FILES = _build_k10_files()
K11_FILES = _build_k11_files()

TASK_TIERS: dict[str, tuple[str, ...]] = {
    "core": ("K1", "K2", "K3", "K4"),
    "hard": ("K5", "K6", "K7", "K8"),
    "deep": ("K9", "K10", "K11"),
    "all": ("K1", "K2", "K3", "K4", "K5", "K6", "K7", "K8", "K9", "K10", "K11"),
}

CODING_TASKS: dict[str, dict[str, Any]] = {
    "K1": {
        "id": "K1",
        "slug": "bugfix_cache_ttl",
        "kind": "single",
        "files": K1_FILES,
        "prompt": K1_PROMPT,
        "hidden_test_path": "tests/test_hidden_k1.py",
        "hidden_test_code": K1_HIDDEN_TEST,
        "timeout_s": 240,
    },
    "K2": {
        "id": "K2",
        "slug": "refactor_money_api",
        "kind": "single",
        "files": K2_FILES,
        "prompt": K2_PROMPT,
        "hidden_test_path": "tests/test_hidden_k2.py",
        "hidden_test_code": K2_HIDDEN_TEST,
        "timeout_s": 240,
    },
    "K3": {
        "id": "K3",
        "slug": "edit_test_fix_loop",
        "kind": "single",
        "files": K3_FILES,
        "prompt": K3_PROMPT,
        "hidden_test_path": "tests/test_hidden_k3.py",
        "hidden_test_code": K3_HIDDEN_TEST,
        "timeout_s": 240,
    },
    "K4": {
        "id": "K4",
        "slug": "multiturn_dev_host",
        "kind": "multiturn",
        "files": K4_FILES,
        "prompts": K4_PROMPTS,
        "hidden_test_path": "tests/test_hidden_k4.py",
        "hidden_test_code": K4_HIDDEN_TEST,
        "timeout_per_turn_s": 180,
    },
    "K5": {
        "id": "K5",
        "slug": "cross_module_refactor_20f",
        "kind": "single",
        "files": K5_FILES,
        "prompt": K5_PROMPT,
        "hidden_test_path": "tests/test_hidden_k5.py",
        "hidden_test_code": K5_HIDDEN_TEST,
        "timeout_s": 420,
    },
    "K6": {
        "id": "K6",
        "slug": "large_file_noisy_diagnostics",
        "kind": "single",
        "files": K6_FILES,
        "prompt": K6_PROMPT,
        "hidden_test_path": "tests/test_hidden_k6.py",
        "hidden_test_code": K6_HIDDEN_TEST,
        "timeout_s": 360,
    },
    "K7": {
        "id": "K7",
        "slug": "long_horizon_host_5turn",
        "kind": "multiturn",
        "files": K7_FILES,
        "prompts": K7_PROMPTS,
        "hidden_test_path": "tests/test_hidden_k7.py",
        "hidden_test_code": K7_HIDDEN_TEST,
        "timeout_per_turn_s": 240,
    },
    "K8": {
        "id": "K8",
        "slug": "concurrency_and_edit_trap",
        "kind": "single",
        "files": K8_FILES,
        "prompt": K8_PROMPT,
        "hidden_test_path": "tests/test_hidden_k8.py",
        "hidden_test_code": K8_HIDDEN_TEST,
        "timeout_s": 360,
    },
    "K9": {
        "id": "K9",
        "slug": "monorepo_contract_migration_28f",
        "kind": "single",
        "files": K9_FILES,
        "prompt": K9_PROMPT,
        "hidden_test_path": "tests/test_hidden_k9.py",
        "hidden_test_code": K9_HIDDEN_TEST,
        "timeout_s": 480,
    },
    "K10": {
        "id": "K10",
        "slug": "needle_diagnosis_noisy_queryengine_16f",
        "kind": "single",
        "files": K10_FILES,
        "prompt": K10_PROMPT,
        "hidden_test_path": "tests/test_hidden_k10.py",
        "hidden_test_code": K10_HIDDEN_TEST,
        "timeout_s": 420,
    },
    "K11": {
        "id": "K11",
        "slug": "long_horizon_8turn_orchestrator",
        "kind": "multiturn",
        "files": K11_FILES,
        "prompts": K11_PROMPTS,
        "hidden_test_path": "tests/test_hidden_k11.py",
        "hidden_test_code": K11_HIDDEN_TEST,
        "timeout_per_turn_s": 240,
    },
}


def materialize_coding_fixture(task_id: str, dst_dir: Path) -> Path:
    """Create an isolated git repository for a coding task."""
    spec = CODING_TASKS[task_id]
    return _init_git_repo(dst_dir, spec["files"])


def grade_coding_workspace(task_id: str, work_dir: Path) -> dict[str, Any]:
    """Run existing tests + injected hidden evaluator on a completed workspace."""
    spec = CODING_TASKS[task_id]
    own_res = subprocess.run(
        [sys.executable, "-m", "unittest", "discover", "-s", "tests", "-v"],
        cwd=work_dir,
        capture_output=True,
        text=True,
        timeout=60,
    )
    hidden_path = work_dir / spec["hidden_test_path"]
    hidden_path.write_text(spec["hidden_test_code"], encoding="utf-8")
    try:
        hidden_res = subprocess.run(
            [sys.executable, "-m", "unittest", "-v", spec["hidden_test_path"]],
            cwd=work_dir,
            capture_output=True,
            text=True,
            timeout=60,
        )
    finally:
        hidden_path.unlink(missing_ok=True)

    diff_stat = subprocess.run(
        ["git", "-C", str(work_dir), "diff", "--stat"],
        capture_output=True,
        text=True,
    ).stdout.strip()
    diff_numstat = subprocess.run(
        ["git", "-C", str(work_dir), "diff", "--numstat"],
        capture_output=True,
        text=True,
    ).stdout.strip()
    files_changed = 0
    lines_added = 0
    lines_deleted = 0
    for line in diff_numstat.splitlines():
        parts = line.split("\t")
        if len(parts) >= 3:
            files_changed += 1
            if parts[0].isdigit():
                lines_added += int(parts[0])
            if parts[1].isdigit():
                lines_deleted += int(parts[1])

    passed = own_res.returncode == 0 and hidden_res.returncode == 0
    return {
        "passed": passed,
        "score_pct": 100.0 if passed else (50.0 if own_res.returncode == 0 else 0.0),
        "own_tests_rc": own_res.returncode,
        "hidden_tests_rc": hidden_res.returncode,
        "own_tests_tail": (own_res.stdout + "\n" + own_res.stderr).strip()[-500:],
        "hidden_tests_tail": (hidden_res.stdout + "\n" + hidden_res.stderr).strip()[-500:],
        "files_changed": files_changed,
        "lines_added": lines_added,
        "lines_deleted": lines_deleted,
        "diff_stat": diff_stat,
    }


def _extract_edit_metrics(agent: dict[str, Any]) -> tuple[int, int]:
    """Return (edit_calls, edit_errors) from parsed agent trajectory."""
    by_name = agent.get("tool_calls_by_name") or {}
    edit_calls = int(by_name.get("edit", 0) or 0)
    errors_by_name = agent.get("tool_errors_by_name")
    if isinstance(errors_by_name, dict) and "edit" in errors_by_name:
        return edit_calls, int(errors_by_name.get("edit", 0) or 0)
    edit_errors = 0
    for call in agent.get("tool_records") or agent.get("tool_calls") or []:
        if isinstance(call, dict) and call.get("name") == "edit" and call.get("is_error"):
            edit_errors += 1
    return edit_calls, edit_errors


def _run_single_arm_trial(
    task_id: str,
    arm: CodingArm,
    trial_idx: int,
    *,
    provider: str,
    model: str,
) -> dict[str, Any]:
    """Execute one (task, arm, trial) in a fresh disposable git fixture."""
    spec = CODING_TASKS[task_id]
    work_dir = TMP_ROOT / "workspaces" / f"{task_id}_{arm.arm_id}_t{trial_idx + 1}"
    materialize_coding_fixture(task_id, work_dir)
    pi_agent_dir = TMP_ROOT / "pi-agent"
    pi_settings = arm.pi_settings if arm.profile == "pi_clean" else None
    bench_tools.apply_pi_agent_settings(pi_agent_dir, pi_settings)

    run_id = f"{task_id.lower()}_{arm.arm_id}_t{trial_idx + 1}"
    ready_ok = True
    if spec["kind"] == "single":
        raw = bench_tools.run_print_scenario(
            run_id,
            arm.profile,
            spec["prompt"],
            str(work_dir),
            timeout_s=spec["timeout_s"],
            extra_args=list(arm.extra_args),
            pi_settings=pi_settings,
        )
        agent = raw.get("agent") or {}
        proc = raw.get("proc") or {}
        wall_s = float(raw.get("wall_s") or 0.0)
        rc = int(raw["rc"]) if raw.get("rc") is not None else -1
        timed_out = bool(raw.get("timed_out", False))
    else:
        session_dir = TMP_ROOT / "sessions" / run_id
        session_dir.mkdir(parents=True, exist_ok=True)
        raw = bench_tools.run_rpc_multi_turn_scenario(
            run_id,
            arm.profile,
            list(spec["prompts"]),
            str(work_dir),
            session_dir,
            timeout_per_turn_s=spec["timeout_per_turn_s"],
            extra_args=list(arm.extra_args),
            pi_settings=pi_settings,
        )
        agent = raw.get("agent") or raw.get("overall_agent") or {}
        proc = raw.get("proc") or {}
        wall_s = float(raw.get("wall_s") or raw.get("total_wall_s") or 0.0)
        if raw.get("rc") is not None:
            rc = int(raw["rc"])
        elif "rc" in raw:
            rc = -1
        else:
            rc = 0
        timed_out = bool(raw.get("timed_out", False))
        ready_ok = raw.get("ready_ok") is not False

    grading = grade_coding_workspace(task_id, work_dir)
    tok = agent.get("tokens") or {}
    edit_calls, edit_errors = _extract_edit_metrics(agent)
    infra_error = timed_out or rc != 0 or not ready_ok
    return {
        "task_id": task_id,
        "arm_id": arm.arm_id,
        "profile": arm.profile,
        "trial": trial_idx + 1,
        "rc": rc,
        "timed_out": timed_out,
        "infra_error": infra_error,
        "wall_s": round(wall_s, 2),
        "accuracy": grading,
        "agent": {
            "turns": int(agent.get("turns", 0) or 0),
            "total_tool_calls": int(agent.get("total_tool_calls", 0) or 0),
            "tool_calls_by_name": agent.get("tool_calls_by_name") or {},
            "tool_errors": int(agent.get("tool_errors", 0) or 0),
            "edit_calls": edit_calls,
            "edit_errors": edit_errors,
            "ttft_ms": agent.get("ttft_ms"),
            "tokens": tok,
        },
        "proc": {
            "self_cpu_ms": proc.get("self_cpu_ms"),
            "self_peak_pss_mb": proc.get("self_peak_pss_mb"),
            "self_peak_rss_mb": proc.get("self_peak_rss_mb"),
        },
        "effective_cost_usd": compute_effective_cost_usd(tok, provider=provider, model=model),
    }


def summarize_coding_scorecard(
    trials_by_task: dict[str, dict[str, list[dict[str, Any]]]],
    *,
    provider: str = "",
    model: str = "",
) -> dict[str, Any]:
    """Compute four-quadrant PK scorecard + paired win/tie/loss with blocked-pair accounting."""
    per_arm_runs: dict[str, list[dict[str, Any]]] = {}
    arm_ids_ordered: list[str] = []
    for task_arms in trials_by_task.values():
        for arm_id, runs in task_arms.items():
            if arm_id not in per_arm_runs:
                per_arm_runs[arm_id] = []
                arm_ids_ordered.append(arm_id)
            per_arm_runs[arm_id].extend(runs)

    quadrants: dict[str, dict[str, Any]] = {}
    for arm_id in arm_ids_ordered:
        runs = per_arm_runs[arm_id]
        n = len(runs)
        valid_runs = [r for r in runs if not r.get("infra_error")]
        passed = sum(1 for r in valid_runs if (r.get("accuracy") or {}).get("passed") is True)
        infra_errors = n - len(valid_runs)

        # Group by task to compute average per-task pass@k and pass^k when trials > 1
        task_pass_at_k: list[float] = []
        task_pass_pow_k: list[float] = []
        for task_arms in trials_by_task.values():
            t_runs = task_arms.get(arm_id) or []
            if not t_runs:
                continue
            tn = len(t_runs)
            tc = sum(1 for r in t_runs if not r.get("infra_error") and (r.get("accuracy") or {}).get("passed"))
            task_pass_at_k.append(compute_pass_at_k(tn, tc, tn))
            task_pass_pow_k.append(compute_pass_pow_k(tn, tc, tn))

        turns = [float((r.get("agent") or {}).get("turns", 0)) for r in valid_runs]
        walls = [float(r.get("wall_s", 0.0)) for r in valid_runs]
        total_tools = sum(int((r.get("agent") or {}).get("total_tool_calls", 0)) for r in valid_runs)
        total_tool_errs = sum(int((r.get("agent") or {}).get("tool_errors", 0)) for r in valid_runs)
        total_edits = sum(int((r.get("agent") or {}).get("edit_calls", 0)) for r in valid_runs)
        total_edit_errs = sum(int((r.get("agent") or {}).get("edit_errors", 0)) for r in valid_runs)

        costs: list[float] = []
        cache_hits: list[float] = []
        collapses = 0
        cpus: list[float] = []
        pss_vals: list[float] = []
        ttfts: list[float] = []
        for r in valid_runs:
            ag = r.get("agent") or {}
            tok = ag.get("tokens") or {}
            cost = r.get("effective_cost_usd")
            if cost is None:
                cost = compute_effective_cost_usd(tok, provider=provider, model=model)
            if isinstance(cost, (int, float)):
                costs.append(float(cost))
            if isinstance(tok.get("cache_hit_pct"), (int, float)):
                cache_hits.append(float(tok["cache_hit_pct"]))
            collapses += int(tok.get("in_session_cache_collapses", 0) or 0)
            if isinstance(ag.get("ttft_ms"), (int, float)):
                ttfts.append(float(ag["ttft_ms"]))
            proc = r.get("proc") or {}
            if isinstance(proc.get("self_cpu_ms"), (int, float)):
                cpus.append(float(proc["self_cpu_ms"]))
            if isinstance(proc.get("self_peak_pss_mb"), (int, float)):
                pss_vals.append(float(proc["self_peak_pss_mb"]))

        total_cost = round(sum(costs), 6) if costs else None
        cost_per_solved = round(total_cost / passed, 6) if (total_cost is not None and passed > 0) else None

        quadrants[arm_id] = {
            "quality": {
                "runs": n,
                "valid_runs": len(valid_runs),
                "infra_errors": infra_errors,
                "passed": passed,
                "pass_rate": round(passed / n, 4) if n > 0 else 0.0,
                "pass_at_k_mean": round(statistics.mean(task_pass_at_k), 4) if task_pass_at_k else 0.0,
                "pass_pow_k_mean": round(statistics.mean(task_pass_pow_k), 4) if task_pass_pow_k else 0.0,
            },
            "efficiency": {
                "median_turns": round(statistics.median(turns), 2) if turns else None,
                "median_wall_s": round(statistics.median(walls), 2) if walls else None,
                "total_tool_calls": total_tools,
                "tool_error_rate_pct": round(total_tool_errs / total_tools * 100.0, 2) if total_tools > 0 else 0.0,
                "edit_calls": total_edits,
                "edit_error_rate_pct": round(total_edit_errs / total_edits * 100.0, 2) if total_edits > 0 else 0.0,
            },
            "economics": {
                "total_effective_cost_usd": total_cost,
                "median_effective_cost_usd": round(statistics.median(costs), 6) if costs else None,
                "cost_per_solved_task_usd": cost_per_solved,
                "median_cache_hit_pct": round(statistics.median(cache_hits), 1) if cache_hits else None,
                "total_cache_collapses": collapses,
            },
            "runtime": {
                "median_self_cpu_ms": round(statistics.median(cpus), 1) if cpus else None,
                "median_peak_pss_mb": round(statistics.median(pss_vals), 2) if pss_vals else None,
                "median_ttft_ms": round(statistics.median(ttfts), 1) if ttfts else None,
            },
        }

    # Strict paired comparisons against pike_default (if present)
    paired_vs_pike: dict[str, dict[str, Any]] = {}
    if "pike_default" in per_arm_runs:
        for other_id in arm_ids_ordered:
            if other_id == "pike_default":
                continue
            pike_wins = 0
            other_wins = 0
            ties = 0
            blocked_pairs = 0
            total_pairs = 0
            for task_id, task_arms in trials_by_task.items():
                p_runs = task_arms.get("pike_default") or []
                o_runs = task_arms.get(other_id) or []
                for p_run, o_run in zip(p_runs, o_runs):
                    total_pairs += 1
                    if p_run.get("infra_error") or o_run.get("infra_error"):
                        blocked_pairs += 1
                        continue
                    p_ok = bool((p_run.get("accuracy") or {}).get("passed"))
                    o_ok = bool((o_run.get("accuracy") or {}).get("passed"))
                    if p_ok and not o_ok:
                        pike_wins += 1
                    elif o_ok and not p_ok:
                        other_wins += 1
                    else:
                        ties += 1
            paired_vs_pike[other_id] = {
                "total_pairs": total_pairs,
                "valid_pairs": total_pairs - blocked_pairs,
                "blocked_pairs": blocked_pairs,
                "pike_wins": pike_wins,
                "other_wins": other_wins,
                "ties": ties,
                "headline_withheld": blocked_pairs > 0,
            }

    return {
        "quadrants": quadrants,
        "paired_vs_pike_default": paired_vs_pike,
    }


def _html_esc(value: Any) -> str:
    return html.escape(str(value), quote=True)


def _fmt_num(value: Any, *, digits: int = 2, suffix: str = "") -> str:
    if not isinstance(value, (int, float)):
        return "—"
    return f"{float(value):.{digits}f}{suffix}"


def _fmt_int(value: Any) -> str:
    if not isinstance(value, (int, float)):
        return "—"
    return str(int(value))


def _fmt_usd(value: Any) -> str:
    if not isinstance(value, (int, float)):
        return "—"
    v = float(value)
    digits = 6 if 0.0 < abs(v) < 0.0001 else 4
    return f"${v:.{digits}f}"


def _fmt_pct(value: Any, *, fraction: bool = False) -> str:
    if not isinstance(value, (int, float)):
        return "—"
    pct = float(value) * 100.0 if fraction else float(value)
    return f"{pct:.1f}%"


def _resolve_trial_cost(trial: dict[str, Any], *, provider: str, model: str) -> float | None:
    cost = trial.get("effective_cost_usd")
    if isinstance(cost, (int, float)):
        return float(cost)
    tok = (trial.get("agent") or {}).get("tokens") or {}
    if isinstance(tok, dict) and any(
        k in tok for k in ("input", "output", "cache_read", "cacheRead", "cache_write", "cacheWrite")
    ):
        return compute_effective_cost_usd(tok, provider=provider, model=model)
    return None


def _render_arm_rows(
    arm_meta: list[dict[str, str]],
    quadrants: dict[str, dict[str, Any]],
    section: str,
    columns: list[tuple[str, Any]],
) -> str:
    rows: list[str] = []
    for arm in arm_meta:
        arm_id = arm["arm_id"]
        q = (quadrants.get(arm_id) or {}).get(section) or {}
        cells = "".join(f"<td class=\"num\">{_html_esc(fn(q))}</td>" for _, fn in columns)
        rows.append(
            f"<tr>"
            f"<td><div class=\"arm-name\">{_html_esc(arm['label'])}</div>"
            f"<div class=\"arm-id\">{_html_esc(arm_id)}</div></td>"
            f"{cells}"
            f"</tr>"
        )
    return "\n".join(rows)


def _render_quadrant_card(
    title: str,
    subtitle: str,
    arm_meta: list[dict[str, str]],
    quadrants: dict[str, dict[str, Any]],
    section: str,
    columns: list[tuple[str, Any]],
) -> str:
    headers = "".join(f"<th class=\"num\">{_html_esc(col)}</th>" for col, _ in columns)
    body = _render_arm_rows(arm_meta, quadrants, section, columns)
    return (
        "<article class=\"card quadrant-card\">"
        f"<header class=\"card-head\"><h2>{_html_esc(title)}</h2>"
        f"<span class=\"card-sub\">{_html_esc(subtitle)}</span></header>"
        "<div class=\"table-wrap\"><table>"
        f"<thead><tr><th>Arm</th>{headers}</tr></thead>"
        f"<tbody>{body}</tbody>"
        "</table></div>"
        "</article>"
    )


def _render_paired_section(paired: dict[str, dict[str, Any]], arm_labels: dict[str, str]) -> str:
    if not paired:
        return ""
    cards: list[str] = []
    for other_id, info in paired.items():
        label = arm_labels.get(other_id, other_id)
        blocked = int(info.get("blocked_pairs", 0) or 0)
        withheld = bool(info.get("headline_withheld"))
        badge = (
            f"<span class=\"pill pill-warn\">HEADLINE WITHHELD ({blocked} blocked)</span>"
            if withheld
            else "<span class=\"pill pill-ok\">PAIRED CLEAN</span>"
        )
        cards.append(
            "<div class=\"paired-item\">"
            f"<div class=\"paired-title\">pike_default vs {_html_esc(label)} {badge}</div>"
            "<div class=\"paired-stats\">"
            f"<span>W-L-T: <strong>{int(info.get('pike_wins', 0) or 0)}-"
            f"{int(info.get('other_wins', 0) or 0)}-{int(info.get('ties', 0) or 0)}</strong></span>"
            f"<span>Valid pairs: <strong>{int(info.get('valid_pairs', 0) or 0)}/"
            f"{int(info.get('total_pairs', 0) or 0)}</strong></span>"
            "</div></div>"
        )
    return (
        "<section class=\"card paired-section\">"
        "<header class=\"card-head\"><h2>Paired Outcomes vs pike_default</h2>"
        "<span class=\"card-sub\">Strict paired accounting (infra errors isolated)</span></header>"
        f"<div class=\"paired-grid\">{''.join(cards)}</div>"
        "</section>"
    )


def _render_per_task_table(
    task_ids: list[str],
    arm_meta: list[dict[str, str]],
    results: dict[str, dict[str, list[dict[str, Any]]]],
    *,
    provider: str,
    model: str,
) -> str:
    arm_labels = {a["arm_id"]: a["label"] for a in arm_meta}
    rows: list[str] = []
    for tid in task_ids:
        task_arms = results.get(tid) or {}
        slug = str((CODING_TASKS.get(tid) or {}).get("slug") or "")
        ordered_arms = [a["arm_id"] for a in arm_meta if a["arm_id"] in task_arms]
        for extra_id in task_arms:
            if extra_id not in ordered_arms:
                ordered_arms.append(extra_id)
        for arm_id in ordered_arms:
            for idx, tr in enumerate(task_arms.get(arm_id) or [], start=1):
                acc = tr.get("accuracy") or {}
                ag = tr.get("agent") or {}
                tok = ag.get("tokens") or {}
                proc = tr.get("proc") or {}
                infra = bool(tr.get("infra_error"))
                passed = bool(acc.get("passed")) and not infra
                if infra:
                    status_html = "<span class=\"pill pill-warn\">INFRA ERR</span>"
                elif passed:
                    status_html = "<span class=\"pill pill-ok\">PASS</span>"
                else:
                    status_html = "<span class=\"pill pill-fail\">FAIL</span>"
                own_rc = acc.get("own_tests_rc")
                hid_rc = acc.get("hidden_tests_rc")
                tests_rc = (
                    f"{own_rc if own_rc is not None else '—'} / {hid_rc if hid_rc is not None else '—'}"
                )
                edits = int(ag.get("edit_calls", 0) or 0)
                edit_errs = int(ag.get("edit_errors", 0) or 0)
                tools = int(ag.get("total_tool_calls", 0) or 0)
                cost = _resolve_trial_cost(tr, provider=provider, model=model)
                files_chg = acc.get("files_changed")
                added = acc.get("lines_added")
                deleted = acc.get("lines_deleted")
                diff_str = (
                    f"{int(files_chg)}f +{int(added or 0)}/-{int(deleted or 0)}"
                    if isinstance(files_chg, int)
                    else "—"
                )
                task_label = f"{tid} · {slug}" if slug else tid
                rows.append(
                    "<tr>"
                    f"<td><strong>{_html_esc(task_label)}</strong></td>"
                    f"<td>{_html_esc(arm_labels.get(arm_id, arm_id))}</td>"
                    f"<td class=\"num\">{_html_esc(tr.get('trial', idx))}</td>"
                    f"<td>{status_html}</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_pct(acc.get('score_pct')))}</td>"
                    f"<td class=\"num\">{_html_esc(tests_rc)}</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_int(ag.get('turns')))}</td>"
                    f"<td class=\"num\">{tools} ({edit_errs}/{edits} edit err)</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_num(tr.get('wall_s'), suffix='s'))}</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_pct(tok.get('cache_hit_pct')))}</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_usd(cost))}</td>"
                    f"<td class=\"num\">{_html_esc(_fmt_num(proc.get('self_peak_pss_mb'), suffix=' MB'))}</td>"
                    f"<td class=\"num\">{_html_esc(diff_str)}</td>"
                    "</tr>"
                )
    body = "\n".join(rows) if rows else "<tr><td colspan=\"13\" class=\"empty\">No trial rows recorded.</td></tr>"
    return (
        "<section class=\"card per-task-card\">"
        "<header class=\"card-head\"><h2>Per-Task Results</h2>"
        "<span class=\"card-sub\">Trial-level accuracy, tool usage, cost, and memory</span></header>"
        "<div class=\"table-wrap\"><table>"
        "<thead><tr>"
        "<th>Task</th><th>Arm</th><th class=\"num\">Trial</th><th>Status</th>"
        "<th class=\"num\">Score</th><th class=\"num\">Own / Hidden RC</th>"
        "<th class=\"num\">Turns</th><th class=\"num\">Tools (Edit Err)</th>"
        "<th class=\"num\">Wall</th><th class=\"num\">Cache Hit</th>"
        "<th class=\"num\">Cost</th><th class=\"num\">Peak PSS</th>"
        "<th class=\"num\">Diff</th>"
        "</tr></thead>"
        f"<tbody>{body}</tbody>"
        "</table></div></section>"
    )


_SCORECARD_CSS = """
:root {
  --bg: #f8fafc;
  --surface: #ffffff;
  --border: #e2e8f0;
  --text: #0f172a;
  --muted: #475569;
  --accent: #2563eb;
  --ok-bg: #dcfce7;
  --ok-fg: #166534;
  --fail-bg: #fee2e2;
  --fail-fg: #991b1b;
  --warn-bg: #fef3c7;
  --warn-fg: #92400e;
}
* { box-sizing: border-box; }
body {
  margin: 0;
  padding: 24px;
  background: var(--bg);
  color: var(--text);
  font-family: system-ui, -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
  line-height: 1.45;
}
.container { max-width: 1320px; margin: 0 auto; display: grid; gap: 16px; }
.hero {
  background: var(--surface);
  border: 1px solid var(--border);
  border-radius: 10px;
  padding: 18px 22px;
}
.hero h1 { margin: 0 0 8px 0; font-size: 1.35rem; }
.meta-chips { display: flex; flex-wrap: wrap; gap: 8px; }
.chip {
  background: #f1f5f9;
  border: 1px solid var(--border);
  border-radius: 999px;
  padding: 3px 10px;
  font-size: 0.8rem;
  color: var(--muted);
}
.chip strong { color: var(--text); }
.quadrants-grid {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  gap: 16px;
}
@media (max-width: 960px) {
  .quadrants-grid { grid-template-columns: 1fr; }
}
.card {
  background: var(--surface);
  border: 1px solid var(--border);
  border-radius: 10px;
  padding: 16px 18px;
}
.card-head {
  display: flex;
  justify-content: space-between;
  align-items: baseline;
  gap: 12px;
  margin-bottom: 12px;
  border-bottom: 1px solid var(--border);
  padding-bottom: 8px;
}
.card-head h2 { margin: 0; font-size: 1.05rem; }
.card-sub { font-size: 0.8rem; color: var(--muted); }
.table-wrap { overflow-x: auto; }
table { width: 100%; border-collapse: collapse; font-size: 0.86rem; }
th, td {
  padding: 7px 8px;
  border-bottom: 1px solid #f1f5f9;
  text-align: left;
  vertical-align: middle;
  white-space: nowrap;
}
th { color: var(--muted); font-weight: 600; font-size: 0.78rem; text-transform: uppercase; letter-spacing: 0.03em; }
.num { text-align: right; font-variant-numeric: tabular-nums; }
.arm-name { font-weight: 600; }
.arm-id { font-size: 0.75rem; color: var(--muted); font-family: ui-monospace, SFMono-Regular, monospace; }
.paired-grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(260px, 1fr)); gap: 10px; }
.paired-item {
  border: 1px solid var(--border);
  border-radius: 8px;
  padding: 10px 12px;
  background: #f8fafc;
}
.paired-title { font-weight: 600; font-size: 0.9rem; margin-bottom: 6px; display: flex; flex-wrap: wrap; gap: 6px; align-items: center; }
.paired-stats { display: flex; gap: 14px; font-size: 0.82rem; color: var(--muted); }
.pill {
  display: inline-block;
  border-radius: 999px;
  padding: 2px 8px;
  font-size: 0.72rem;
  font-weight: 700;
  letter-spacing: 0.03em;
}
.pill-ok { background: var(--ok-bg); color: var(--ok-fg); }
.pill-fail { background: var(--fail-bg); color: var(--fail-fg); }
.pill-warn { background: var(--warn-bg); color: var(--warn-fg); }
.empty { text-align: center; color: var(--muted); padding: 16px; }
"""


def render_coding_scorecard_html(summary: dict[str, Any]) -> str:
    """Render a self-contained four-quadrant Coding PK HTML scorecard from summary data."""
    env = summary.get("env") or {}
    results = summary.get("results") or {}
    provider = str(env.get("provider") or "")
    model = str(env.get("model") or "")
    scorecard = summary.get("scorecard") or summarize_coding_scorecard(
        results, provider=provider, model=model
    )
    quadrants = scorecard.get("quadrants") or {}
    paired = scorecard.get("paired_vs_pike_default") or {}

    arm_meta: list[dict[str, str]] = []
    seen_arms: set[str] = set()
    for item in summary.get("arms") or []:
        if isinstance(item, dict) and item.get("arm_id"):
            aid = str(item["arm_id"])
            seen_arms.add(aid)
            arm_meta.append({
                "arm_id": aid,
                "label": str(item.get("label") or aid),
                "profile": str(item.get("profile") or ""),
            })
    for aid in quadrants:
        if aid not in seen_arms:
            seen_arms.add(aid)
            arm_meta.append({"arm_id": aid, "label": aid, "profile": ""})
    for task_arms in results.values():
        if isinstance(task_arms, dict):
            for aid in task_arms:
                if aid not in seen_arms:
                    seen_arms.add(aid)
                    arm_meta.append({"arm_id": aid, "label": aid, "profile": ""})

    task_ids = [str(t) for t in (summary.get("tasks") or list(results.keys()))]
    arm_labels = {a["arm_id"]: a["label"] for a in arm_meta}

    chips = [
        ("Provider/Model", f"{provider or 'unknown'}/{model or 'unknown'}"),
        ("Thinking", str(env.get("thinking") or "—")),
        ("Protocols", f"pike={env.get('pike_protocol') or '—'} | pi={env.get('pi_protocol') or '—'}"),
        ("Tasks", ", ".join(task_ids) if task_ids else "—"),
        ("Trials", str(summary.get("trials") or "—")),
        ("Timestamp", str(env.get("timestamp") or "—")),
    ]
    chips_html = "".join(
        f"<span class=\"chip\"><strong>{_html_esc(k)}:</strong> {_html_esc(v)}</span>"
        for k, v in chips
    )

    quality_card = _render_quadrant_card(
        "Quality",
        "Pass rate & multi-trial consistency",
        arm_meta,
        quadrants,
        "quality",
        [
            ("Passed/Runs", lambda q: f"{_fmt_int(q.get('passed'))}/{_fmt_int(q.get('runs'))}"),
            ("Pass Rate", lambda q: _fmt_pct(q.get("pass_rate"), fraction=True)),
            ("pass@k", lambda q: _fmt_pct(q.get("pass_at_k_mean"), fraction=True)),
            ("pass^k", lambda q: _fmt_pct(q.get("pass_pow_k_mean"), fraction=True)),
            ("Infra Err", lambda q: _fmt_int(q.get("infra_errors"))),
        ],
    )
    efficiency_card = _render_quadrant_card(
        "Efficiency",
        "Turns, wall latency & edit precision",
        arm_meta,
        quadrants,
        "efficiency",
        [
            ("Med Turns", lambda q: _fmt_num(q.get("median_turns"), digits=1)),
            ("Med Wall", lambda q: _fmt_num(q.get("median_wall_s"), suffix="s")),
            ("Tools", lambda q: _fmt_int(q.get("total_tool_calls"))),
            ("Tool Err", lambda q: _fmt_pct(q.get("tool_error_rate_pct"))),
            ("Edits", lambda q: _fmt_int(q.get("edit_calls"))),
            ("Edit Err", lambda q: _fmt_pct(q.get("edit_error_rate_pct"))),
        ],
    )
    economics_card = _render_quadrant_card(
        "Economics",
        "Effective cost & prompt cache stability",
        arm_meta,
        quadrants,
        "economics",
        [
            ("Total Cost", lambda q: _fmt_usd(q.get("total_effective_cost_usd"))),
            ("Med Cost", lambda q: _fmt_usd(q.get("median_effective_cost_usd"))),
            ("Cost/Solved", lambda q: _fmt_usd(q.get("cost_per_solved_task_usd"))),
            ("Cache Hit", lambda q: _fmt_pct(q.get("median_cache_hit_pct"))),
            ("Collapses", lambda q: _fmt_int(q.get("total_cache_collapses"))),
        ],
    )
    runtime_card = _render_quadrant_card(
        "Runtime",
        "Process CPU, memory & TTFT",
        arm_meta,
        quadrants,
        "runtime",
        [
            ("Med CPU", lambda q: _fmt_num(q.get("median_self_cpu_ms"), digits=1, suffix=" ms")),
            ("Med Peak PSS", lambda q: _fmt_num(q.get("median_peak_pss_mb"), suffix=" MB")),
            ("Med TTFT", lambda q: _fmt_num(q.get("median_ttft_ms"), digits=1, suffix=" ms")),
        ],
    )

    paired_html = _render_paired_section(paired, arm_labels)
    per_task_html = _render_per_task_table(
        task_ids, arm_meta, results, provider=provider, model=model
    )

    return (
        "<!DOCTYPE html>\n"
        "<html lang=\"en\">\n"
        "<head>\n"
        "<meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
        "<title>Pike Coding PK Scorecard</title>\n"
        f"<style>{_SCORECARD_CSS}</style>\n"
        "</head>\n"
        "<body>\n"
        "<main class=\"container\">\n"
        "<section class=\"hero\">\n"
        "<h1>Pike Coding PK Scorecard</h1>\n"
        f"<div class=\"meta-chips\">{chips_html}</div>\n"
        "</section>\n"
        f"{paired_html}\n"
        "<section class=\"quadrants-grid\">\n"
        f"{quality_card}\n"
        f"{efficiency_card}\n"
        f"{economics_card}\n"
        f"{runtime_card}\n"
        "</section>\n"
        f"{per_task_html}\n"
        "</main>\n"
        "</body>\n"
        "</html>\n"
    )


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Tiers: core (K1-K4), hard (K5-K8), deep (K9-K11), all (K1-K11).",
    )
    add_common_args(parser, "coding", work_repo=True)
    parser.add_argument(
        "--tasks",
        default=None,
        help="Comma-separated task IDs from K1..K11 (overrides --tier; default: K1,K2,K3,K4)",
    )
    parser.add_argument(
        "--tier",
        choices=("core", "hard", "deep", "all"),
        default="core",
        help="Task tier shortcut when --tasks is omitted: core (K1-K4), hard (K5-K8), deep (K9-K11), all (K1-K11)",
    )
    parser.add_argument(
        "--trials",
        type=int,
        default=1,
        help="Independent trials per task with alternating arm order (default: 1; recommend >=3 for pass@k/pass^k)",
    )
    parser.add_argument(
        "--protocol",
        default=PROTOCOL_OVERRIDE,
        help="Override wire protocol in isolated configs (e.g. openai_responses; auto-inferred for Codex/Responses-only models)",
    )
    parser.add_argument(
        "--include-codemode",
        action="store_true",
        help="Also include pi_codemode arm alongside Pike's default-on codemode",
    )
    parser.add_argument(
        "--arm-filter",
        "--arms",
        dest="arm_filter",
        default=None,
        help="Optional comma-separated substring filter for arm IDs (e.g. 'pike_default,pi_aligned'; 'pike_codemode' aliases 'pike_default')",
    )
    parser.add_argument(
        "--summary-json",
        default=None,
        help="Render HTML from an existing coding summary.json instead of running live trials",
    )
    parser.add_argument(
        "--export-html",
        default=None,
        help="Export a self-contained four-quadrant HTML scorecard to PATH",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    global TMP_ROOT, PROTOCOL_OVERRIDE
    args = parse_args(argv)
    if args.summary_json:
        summary_in = Path(args.summary_json).expanduser().resolve()
        summary_data = json.loads(summary_in.read_text(encoding="utf-8"))
        html_out = (
            Path(args.export_html).expanduser().resolve()
            if args.export_html
            else summary_in.with_suffix(".html")
        )
        html_out.parent.mkdir(parents=True, exist_ok=True)
        html_out.write_text(render_coding_scorecard_html(summary_data), encoding="utf-8")
        print(f"[DONE] Exported coding PK HTML scorecard to {html_out}", flush=True)
        return 0

    PROTOCOL_OVERRIDE = infer_default_protocol(
        PROVIDER,
        MODEL,
        explicit_protocol=args.protocol or None,
    )
    apply_common_args(sys.modules[__name__], args, work_repo=True)

    if args.tasks:
        task_ids = [t.strip().upper() for t in args.tasks.split(",") if t.strip()]
    else:
        task_ids = list(TASK_TIERS[args.tier])
    unknown = [t for t in task_ids if t not in CODING_TASKS]
    if unknown:
        print(f"Unknown task IDs: {unknown} (valid: {list(CODING_TASKS)})", file=sys.stderr)
        return 2

    arms = build_coding_arms(include_codemode=args.include_codemode, arm_filter=args.arm_filter)
    if not arms:
        print("No arms selected after --arm-filter.", file=sys.stderr)
        return 2

    orig_home = Path.home()
    TMP_ROOT = temporary_root(args.tmp_root, "pike-bench-coding-")
    for name in ("pike-agent", "pi-agent"):
        (TMP_ROOT / name).mkdir(parents=True, exist_ok=True)

    bench_tools.seed_isolated_provider_configs(
        orig_home,
        TMP_ROOT,
        provider=PROVIDER,
        model=MODEL,
        protocol_override=PROTOCOL_OVERRIDE,
    )
    isolate_home(TMP_ROOT)

    # Wire bench_tools globals so its print/rpc drivers use our resolved binaries & isolated tmp root
    bench_tools.PIKE_BIN = PIKE_BIN
    bench_tools.PI_BIN = PI_BIN
    bench_tools.TMP_ROOT = TMP_ROOT
    bench_tools.SESSIONS_DIR = TMP_ROOT / "sessions"
    bench_tools.OUT_DIR = OUT_DIR
    bench_tools.PROVIDER = PROVIDER
    bench_tools.MODEL = MODEL
    bench_tools.THINKING = THINKING
    bench_tools.PROTOCOL_OVERRIDE = PROTOCOL_OVERRIDE

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    trials = max(1, args.trials)
    trials_by_task: dict[str, dict[str, list[dict[str, Any]]]] = {
        tid: {arm.arm_id: [] for arm in arms} for tid in task_ids
    }

    try:
        for tid in task_ids:
            print(f"=== Coding PK Task {tid} ({CODING_TASKS[tid]['slug']}) ===", flush=True)
            for trial_idx in range(trials):
                ordered_arms = rotate_arms_for_trial(arms, trial_idx)
                order_str = " -> ".join(a.arm_id for a in ordered_arms)
                print(f"  [trial {trial_idx + 1}/{trials}] order: {order_str}", flush=True)
                for arm in ordered_arms:
                    res = _run_single_arm_trial(
                        tid,
                        arm,
                        trial_idx,
                        provider=PROVIDER,
                        model=MODEL,
                    )
                    trials_by_task[tid][arm.arm_id].append(res)
                    ag = res["agent"]
                    acc = res["accuracy"]
                    print(
                        f"    {arm.arm_id:14s} | pass={acc['passed']} "
                        f"turns={ag['turns']} tools={ag['total_tool_calls']} "
                        f"edit_err={ag['edit_errors']}/{ag['edit_calls']} "
                        f"wall={res['wall_s']}s pss={res['proc']['self_peak_pss_mb']}MB",
                        flush=True,
                    )

        scorecard = summarize_coding_scorecard(trials_by_task, provider=PROVIDER, model=MODEL)
        protocols = bench_tools.resolve_effective_protocols(TMP_ROOT, PROVIDER, MODEL)
        env_info = {
            "pike_bin": PIKE_BIN,
            "pi_bin": PI_BIN,
            **PI_TARGET_META,
            "provider": PROVIDER,
            "model": MODEL,
            "thinking": THINKING,
            "protocol_override": PROTOCOL_OVERRIDE,
            **protocols,
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        }
        summary = {
            "env": env_info,
            "tasks": task_ids,
            "trials": trials,
            "arms": [
                {
                    "arm_id": a.arm_id,
                    "profile": a.profile,
                    "label": a.label,
                    "tools_desc": a.tools_desc,
                }
                for a in arms
            ],
            "scorecard": scorecard,
            "results": trials_by_task,
        }
        summary_path = OUT_DIR / "summary.json"
        summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
        print(f"[DONE] Saved coding PK summary to {summary_path}", flush=True)
        if args.export_html:
            html_out = Path(args.export_html).expanduser().resolve()
            html_out.parent.mkdir(parents=True, exist_ok=True)
            html_out.write_text(render_coding_scorecard_html(summary), encoding="utf-8")
            print(f"[DONE] Exported coding PK HTML scorecard to {html_out}", flush=True)
        return 0
    finally:
        shutil.rmtree(TMP_ROOT, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
