# Domain Docs

Single-context layout for domain documentation consumed by engineering skills when exploring the codebase:

```
/
├── GLOSSARY.md
├── docs/adr/
│   └── NNNN-kebab-case.md
└── src/
```

## Before exploring, read these

- **`GLOSSARY.md`** at the repo root.
- **`docs/adr/`** for any accepted ADR touching the area you are working in.

If either is absent, **proceed silently**: `/domain-modeling` (reached via `/grill-with-docs` and `/improve-codebase-architecture`) creates them lazily when terms or decisions crystallize.

## Use the glossary's vocabulary

Name domain concepts (in issue titles, refactor proposals, hypotheses, and test names) using the canonical terms in `GLOSSARY.md` rather than `_Avoid_` synonyms. When a needed concept is missing from `GLOSSARY.md`, either align it to an existing term or flag the gap for `/domain-modeling`.

## Flag ADR conflicts

When proposed work contradicts an accepted ADR, surface the conflict explicitly instead of overriding it silently:

> _Contradicts ADR-NNNN (decision title), but worth reopening because…_
