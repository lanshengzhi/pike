#!/usr/bin/env python3
"""Self-contained Coding Agent PK benchmark suite (Pike vs Pi).

Evaluates real coding workflows across isolated disposable git repositories with
deterministic hidden unit-test graders (standard library `python3 -m unittest`,
zero external repo or package-manager dependencies):

  K1 (bugfix_cache_ttl)   — Bug localization & minimal fix in a multi-file LRU+TTL cache
  K2 (refactor_money_api) — Multi-file float-to-integer-cents Money API refactor
  K3 (edit_test_fix_loop) — Diagnose & fix 4 failing tests across an expression evaluator
  K4 (multiturn_dev_host) — 3-turn continuous dev + mid-session requirement change
                            via Pike `--mode host` vs Pi `--mode rpc`

Arms:
  - `pike_default`: Pike out-of-the-box (6 tools: read, bash, edit, write, grep, find)
  - `pi_default`:   Pi out-of-the-box (4 tools: read, bash, edit, write)
  - `pi_aligned`:   Pi with `--tools +grep,+find` (6 tools, matching Pike's default)
  - Optional `--include-codemode`: adds `pike_codemode` and `pi_codemode`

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
    """Build the default Pike vs Pi coding PK arm matrix."""
    arms: list[CodingArm] = [
        CodingArm(
            arm_id="pike_default",
            profile="pike",
            label="Pike default (6 tools)",
            tools_desc="read,bash,edit,write,grep,find",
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
        arms.extend(
            [
                CodingArm(
                    arm_id="pike_codemode",
                    profile="pike",
                    label="Pike +codemode (mode=on)",
                    tools_desc="read,bash,edit,write,grep,find,codemode",
                    extra_args=("--tools", "+codemode", "--codemode-mode", "on"),
                ),
                CodingArm(
                    arm_id="pi_codemode",
                    profile="pi_clean",
                    label="Pi +codemode (aligned 6 tools + codemode)",
                    tools_desc="read,bash,edit,write,grep,find,codemode",
                    extra_args=("-e", "builtin:codemode", "--tools", "+grep,+find,+codemode"),
                    pi_settings={"codemode": {"mode": "on"}},
                ),
            ]
        )

    if arm_filter:
        tokens = [t.strip().lower() for t in arm_filter.split(",") if t.strip()]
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
        default="K1,K2,K3,K4",
        help="Comma-separated task IDs from K1,K2,K3,K4 (default: K1,K2,K3,K4)",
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
        help="Override wire protocol in isolated configs (e.g. openai_responses; or PIKE_BENCH_PROTOCOL)",
    )
    parser.add_argument(
        "--include-codemode",
        action="store_true",
        help="Also include pike_codemode and pi_codemode arms",
    )
    parser.add_argument(
        "--arm-filter",
        default=None,
        help="Optional comma-separated substring filter for arm IDs (e.g. 'pike_default,pi_aligned')",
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

    PROTOCOL_OVERRIDE = args.protocol or None
    apply_common_args(sys.modules[__name__], args, work_repo=True)

    task_ids = [t.strip().upper() for t in args.tasks.split(",") if t.strip()]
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
