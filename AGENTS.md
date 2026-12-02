# AGENTS.md

Repository conventions for this project.

## Merging

- Squash merge only. Do not create merge commits.

## Versioning

- Versions are `vYY.MM.DD.HHMM` in UTC, e.g. `v26.11.28.2056`.

## Python style

- The `tools/` scripts are linted and formatted with ruff; settings are in
  `pyproject.toml`.
- Before committing: `ruff check --fix tools && ruff format tools`.
- Hooks are available in `.pre-commit-config.yaml`; install them once with
  `uvx pre-commit install` (or `pre-commit install`).
- The C sources stay hand-formatted in the NetBSD/kernel style. No C formatter
  is enforced: clang-format rewrites the tab-aligned `#define` blocks and
  continuation lines that the port and the iOS tools rely on for readability.

## Commit messages

Subject plus body only — no trailers of any kind.

- No `Co-authored-by`, `Signed-off-by` or `Reviewed-by` lines.
- No AI attribution: no "Generated with ..." line, no assistant or model named
  anywhere in the message, and no AI-naming trailer.
