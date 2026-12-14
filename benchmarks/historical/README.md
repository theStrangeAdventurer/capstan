# Historical benchmark artifacts

Index of preserved benchmark evidence. The main `README.md` links only to the
latest report; drill into older runs here.

## Aider Polyglot agent comparisons

| Date | Report | Model | Score (Capstan / OpenCode) |
|------|--------|-------|----------------------------|
| 2026-12-15 | [polyglot-openrouter-v4.1-flash-20261215](polyglot-openrouter-v4.1-flash-20261215/README.md) | DeepSeek V4.1 Flash (OpenRouter, medium) | 36/36 / 36/36 |
| 2026-08-28 | [polyglot-openrouter-20260828](polyglot-openrouter-20260828/README.md) | DeepSeek V4 Pro (OpenRouter, medium) | 24/24 / 23/24 |
| 2026-08-29 | `polyglot-direct-prompt-20260829/` | direct DeepSeek (exploratory, dirty worktree) | see its README |
| 2026-07-31 | `polyglot-mini-v2-20260731/results.json` | Promptfoo export, 72 attempts | see CSV one level up |

This directory preserves the machine-readable evidence behind the public
2026-06-28 runtime-footprint and 2026-07-31 Aider Polyglot reports.

- `polyglot-mini-v2-20260731/results.json` is the full Promptfoo result export
  for all 72 quality attempts. The compact CSV one directory up is the
  publication-oriented table derived from it.
- `runtime-footprint-20260628/` contains the runner's `static.csv`, `runs.csv`,
  `idle.csv`, `config.txt`, and `summary.md`. The compact CSV one directory up
  contains the 30 per-run CPU and RSS observations used in the public report.
- `polyglot-direct-prompt-20260829/` contains a compact 72-attempt CSV and trace
  analysis for an exploratory direct-DeepSeek comparison after prompt and
  completion-review changes. Its dirty Capstan worktree makes it research
  evidence rather than a publishable release result.

Absolute home and temporary paths have been replaced with `<home>` and `<tmp>`.
Promptfoo's cache/database and per-run stdout/stderr logs are excluded: they are
not required to verify the published aggregates and can contain machine-local
paths or model output.

These are historical results, not current Capstan measurements. New runs use
the checked-in harnesses in `../polyglot/` and `../footprint/` and write their
complete artifacts to ignored output directories.
