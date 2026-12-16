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
  K6 (large_file_noisy_diagnostics) — 2,400+ line module with 4 subtle bugs + >85 KiB noisy test output
  K7 (long_horizon_host_5turn)   — 5-turn continuous WAL/MVCC/compaction KV store session (host vs rpc)
  K8 (concurrency_and_edit_trap) — Threaded DAG scheduler with 3 concurrency bugs & repetitive edit trap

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
        "        # BUG 1: off-by-one — entries with now == expires_at should be expired\n"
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
        "        # BUG 2: does not purge expired entries before checking capacity, so\n"
        "        # inserting a new key when another entry is already expired evicts a live key.\n"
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
        "        # BUG 3: accidentally resets expiration to now + default_ttl\n"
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
        "        # BUG: unary binds tighter than power in parse_pow below, OR power is left-associative\n"
        '        if self.peek().kind == "OP" and self.peek().value in ("+", "-"):\n'
        "            op = self.advance().value\n"
        '            return ("unary", op, self.parse_unary())\n'
        "        return self.parse_pow()\n"
        "\n"
        "    def parse_pow(self) -> Any:\n"
        "        node = self.parse_atom()\n"
        "        # BUG: left-associative loop instead of right-associative recursion\n"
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
        "                # BUG: reports wrong pos (0 instead of self.peek().pos)\n"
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
        "            # BUG: leaks ZeroDivisionError instead of raising EvalError\n"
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
            "        # BUG: non-atomic — partial mutations from earlier events survive a mid-batch failure.\n"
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
        "            # BUG 1: omits `end` when `(end - start) % step == 0` (should be end + 1)",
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
        "    # BUG 2: sums each clipped window independently without merging overlapping intervals",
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
        "    # BUG 3: sorts specificity ascending instead of descending (-r.specificity)",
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
        "            # BUG 4: resets hour to 0 without incrementing day!",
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
            "\n"
            "def _emit_trace(stage: str, count: int) -> None:\n"
            "    for i in range(count):\n"
            '        print(f"[TRACE][{stage}] step={i:04d} status=OK detail=chronokit_scheduler_audit_frame_{i:04d}")\n'
            "    sys.stdout.flush()\n"
            "\n"
            "\n"
            "class TestChronoKitEngine(unittest.TestCase):\n"
            "    @classmethod\n"
            "    def tearDownClass(cls) -> None:\n"
            "        # Post-run audit dump (~700 lines) to exercise noisy output truncation/extraction\n"
            "        for i in range(700):\n"
            '            print(f"[AUDIT][POST_RUN] bucket={i:04d} checksum=ok_0x{i * 37:06x} summary=nominal")\n'
            "        sys.stdout.flush()\n"
            "\n"
            "    def test_01_cron_step_range_inclusive_upper_bound(self) -> None:\n"
            '        _emit_trace("CRON_PARSE", 580)\n'
            '        got = parse_cron_field("0-10/5", 0, 59)\n'
            "        if got != {0, 5, 10}:\n"
            '            print(f"FAIL: parse_cron_field(\'0-10/5\') returned {sorted(got)}, expected [0, 5, 10]")\n'
            "        self.assertEqual(got, {0, 5, 10})\n"
            "\n"
            "    def test_02_blackout_overlap_merges_intervals(self) -> None:\n"
            '        _emit_trace("BLACKOUT_MERGE", 640)\n'
            "        got = compute_blackout_overlap(0, 60, [(10, 30), (20, 40)])\n"
            "        if got != 30:\n"
            '            print(f"FAIL: compute_blackout_overlap double-counted overlap: got {got}, expected 30")\n'
            "        self.assertEqual(got, 30)\n"
            "\n"
            "    def test_03_rule_priority_specificity_tiebreaker(self) -> None:\n"
            '        _emit_trace("RULE_PRIORITY", 640)\n'
            "        rules = [\n"
            '            RuleSpec("r_generic", priority=10, specificity=1, match_tags={"env": "prod"}),\n'
            '            RuleSpec("r_exact", priority=10, specificity=5, match_tags={"env": "prod", "tier": "gold"}),\n'
            "        ]\n"
            '        winner = resolve_effective_priority(rules, {"env": "prod", "tier": "gold"})\n'
            '        if winner is None or winner.rule_id != "r_exact":\n'
            '            print(f"FAIL: resolve_effective_priority picked {winner.rule_id if winner else None}, expected r_exact")\n'
            "        self.assertIsNotNone(winner)\n"
            '        self.assertEqual(winner.rule_id, "r_exact")\n'
            "\n"
            "    def test_04_next_valid_minute_midnight_rollover(self) -> None:\n"
            '        _emit_trace("NEXT_MINUTE", 120)\n'
            "        start = TimePoint(day=3, hour=23, minute=50).to_total_minutes()\n"
            "        got = next_valid_minute(start, {0, 30}, {2, 23})\n"
            "        expected = TimePoint(day=4, hour=2, minute=0).to_total_minutes()\n"
            "        if got != expected:\n"
            '            print(f"FAIL: next_valid_minute returned {TimePoint.from_total_minutes(got)}, expected {TimePoint.from_total_minutes(expected)}")\n'
            "        self.assertEqual(got, expected)\n"
            "\n"
            "\n"
            'if __name__ == "__main__":\n'
            "    unittest.main()\n"
        ),
    }


K6_PROMPT = (
    "Run `python3 -m unittest discover -s tests -v` in this repository. "
    "The test runner emits verbose trace/audit output (~85+ KiB) and fails on 4 distinct bugs spread across the ~2,450-line `chronokit/engine.py` module. "
    "Locate and fix all 4 bugs cleanly in `chronokit/engine.py`: "
    "(1) `parse_cron_field` step-range upper-bound inclusion, "
    "(2) `compute_blackout_overlap` merging overlapping blackout intervals before summing, "
    "(3) `resolve_effective_priority` breaking equal-priority ties by highest specificity (then `rule_id`), and "
    "(4) `next_valid_minute` advancing the day properly on midnight rollover. "
    "Verify all tests pass with `python3 -m unittest discover -s tests -v`."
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
            "        # BUG (Turn 1): does not recover from truncated/corrupt tail frames.\n"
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
            "            # BUG A helper: invokes callbacks while holding token._lock\n"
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
            "        # BUG A: holds self._lock while calling self._token.cancel() -> AB/BA deadlock!\n"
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
            "    # Structurally repetitive state-transition helpers (classic edit-ambiguity trap)\n"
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
            "        # BUG A2: invokes on_complete while holding self._lock\n"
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
            "        # BUG B: notify=False forgets to wake threads blocked in wait_for()\n"
            "        self._latch.mark_finished(node_id, notify=False)\n"
            "        # Propagate cancellation to downstream nodes, also without notifying!\n"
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
            "        # BUG C: checks readiness without atomically claiming PENDING -> READY under lock!\n"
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
    "Diagnose and fix three real concurrency/lifecycle bugs in `dagrunner/` (`cancellation.py`, `scheduler.py`): "
    "(1) AB/BA lock-ordering deadlock when `DAGScheduler.cancel()` and `CancellationToken.cancel()` run concurrently or when `on_complete` callbacks call `scheduler.status()` (never invoke external callbacks or `token.cancel()` while holding internal locks); "
    "(2) missed `Condition.notify_all()` wakeup when an upstream node fails so downstream waiters in `wait_for(node_id, timeout=...)` hang until timeout instead of waking immediately as `FAILED`/`CANCELLED`; "
    "(3) diamond-DAG duplicate execution race where two parent nodes finishing concurrently both submit the shared join node to the worker pool (must atomically check dependencies and transition `PENDING -> READY` under a single lock acquisition). "
    "Add deterministic concurrency regression tests in `tests/test_dag.py` and verify with `python3 -m unittest discover -s tests -v`."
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


K5_FILES = _build_k5_files()
K6_FILES = _build_k6_files()
K7_FILES = _build_k7_files()
K8_FILES = _build_k8_files()

TASK_TIERS: dict[str, tuple[str, ...]] = {
    "core": ("K1", "K2", "K3", "K4"),
    "hard": ("K5", "K6", "K7", "K8"),
    "all": ("K1", "K2", "K3", "K4", "K5", "K6", "K7", "K8"),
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
    parser = argparse.ArgumentParser(description=__doc__)
    add_common_args(parser, "coding", work_repo=True)
    parser.add_argument(
        "--tasks",
        default=None,
        help="Comma-separated task IDs from K1..K8 (overrides --tier; default: K1,K2,K3,K4)",
    )
    parser.add_argument(
        "--tier",
        choices=("core", "hard", "all"),
        default="core",
        help="Task tier shortcut when --tasks is omitted: core (K1-K4), hard (K5-K8), all (K1-K8)",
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
