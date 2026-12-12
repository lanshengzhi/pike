# Pike

Linux-native C++23 coding-agent runtime (`-fno-exceptions -fno-rtti`).

## Verification

- Targeted tests: `./scripts/check.sh "<test-pattern>" ["<subcase-pattern>"]`
- Sanitizers (ASan/UBSan): `./scripts/check.sh --sanitize "<test-pattern>"`
- Finish gate (required before completion): `./scripts/check.sh`
- Testing module internals: tests can't include `src/` headers (enforced by the architecture rules); lift the seam to `include/pike/<module>/` like `RenderScheduler.hpp`.

## Agent skills

- **Issue tracker**: When reading, filing, or linking GitHub issues or tickets in `lanshengzhi/pike`, read [docs/agents/issue-tracker.md](./docs/agents/issue-tracker.md).
- **Triage labels**: When triaging issues or applying canonical workflow labels, read [docs/agents/triage-labels.md](./docs/agents/triage-labels.md).
- **Domain docs**: When designing, naming domain concepts, or checking ADRs (single-context layout), read [docs/agents/domain.md](./docs/agents/domain.md).
