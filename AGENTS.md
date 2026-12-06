# duckdb-odata Development Guidelines

> Chinese version: `AGENTS.zh.md`.

This file records the engineering conventions actually used in the current development sessions for this project. Follow them when working in this repository.

## 1. Workspace conventions

- Prefer absolute paths for tool arguments (e.g. `<repo-root>/src/...`).
- `.codebuddy/` is project data, not a temporary cache. Never delete it.
- `docs/design.md` is a local design draft and is not versioned. Version status is tracked in `docs/task/README.md` and the per-version `docs/task/vX.md` files.
- The workspace may contain pre-existing unrelated changes or untracked files. Stage only paths relevant to the current task; never sweep them into a commit.

## 2. Build and verification

- Use `make -j16` for regular builds.
- SQL tests: `make test` (equivalent to running `test/sql/*`).
- HTTP tests: `make test-http`, covering `odata_http_test.py`, `odata_write_test.py`, `odata_v02_test.py`, and `odata_v03_test.py`.
- Streaming benchmark: `make bench-http`. It records latency, throughput, and RSS only; no fixed thresholds.
- DuckDB v1.5.6 build:
  - Source: `./duckdb/v1.5.6`
  - Output: `build/release-1.5.6`
  - Do not clean the output directory after a successful build.
  - Compatibility changes must be verified on both the current DuckDB version and v1.5.6. Never claim a check passed unless it actually ran.

## 3. Code style and quality checks

- Follow the repository-root `.clang-format` and `.clang-tidy` for C++.
- Before committing:
  - Run `make format-check`.
  - If it reports differences, run `make format-fix` and re-check.
  - CI Format Check uses `clang-format-11` and `black==24.*`; do not rely only on a newer local formatter.
- Python test scripts are formatted with `black`. After adding or modifying `test/http/*.py`, run `make format-check`.
- Run `clang-tidy` on changed C++ translation units. The project enables `WarningsAsErrors '*'`: fix newly introduced diagnostics. Warnings originating in DuckDB headers can be filtered out with `--header-filter` restricted to the project's `src/`.
- Report only checks that were actually executed; explicitly call out any check that did not finish.

## 4. DuckDB cross-version compatibility

- Handle cross-version differences centrally through feature detection in `src/common/duckdb_compat.hpp`. Do not rely on version macros that are not exported to out-of-tree extensions.
- Known incompatibilities and replacements:
  - `Connection::Submit` (newer versions only) → `Prepare` / `Execute`
  - `LogicalTypeId::TIMESTAMP_TZ_NS`, `TUPLE`, `TupleType` (newer versions only) → conditional compilation or removal
  - `std::make_unique<duckdb::QueryResult>` (abstract in v1.5.6) → `duckdb::make_uniq<duckdb::MaterializedQueryResult>`
- If the target branch lacks a compatibility fix that exists on another branch, deliberately bring the source changes into the working tree and state that clearly in the delivery notes.

## 5. Feature development workflow

- For multi-step tasks, create a todo list first and update item status when starting and completing work.
- When changing a feature, update all of the following:
  - the corresponding checklist in `docs/task/vX.md`
  - the version status in `docs/task/README.md`
  - the support matrix and limitations in `docs/odata-support.md`
  - affected authentication, authorization, or configuration entries in `docs/security.md`
- Add new tests under `test/sql/` or `test/http/`. When adding a new HTTP suite, also update the `test-http` target in `Makefile`.
- When compiling queries, literals must be bound as parameters and identifiers must come from the entity model and be quote-escaped. Never concatenate URL text or user input directly into SQL.
- Streaming serialization encodes rows incrementally per DataChunk. Do not materialize the whole result set into one large JSON string inside the extension.

## 6. Git commits

- Commit automatically in small, focused steps as work progresses, so the evolution history is preserved. Each commit should cover one coherent change and pass the relevant checks.
- Run `git push` only when explicitly requested; never push otherwise.
- Use English conventional commit messages such as `feat: ...`, `fix: ...`, `style: ...`, with a short body describing the key changes.
- Before staging, confirm scope with `git status --short`. Exclude any pre-existing unrelated modifications or untracked files; never include them just because they are dirty.
- After committing, re-check `git log` and the remaining working tree to confirm nothing unrelated was committed.

## 7. Communication language

- When the user writes in Chinese, deliver explanations and summaries in Chinese; code, commit messages, and identifiers remain in English.
