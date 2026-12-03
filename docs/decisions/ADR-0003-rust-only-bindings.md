# ADR-0003: Keep only the Rust binding

- Status: accepted (owner decision, 2026-12-03); supersedes the part of ADR-0002 decision 3 that keeps the binding
  template files untested
- Date: 2026-12-03

## Context

ADR-0002 decision 3 dropped the Swift, Go, Node and Python binding tests from CI but kept their template files in the
repository, untested. The consumers are Rust programs that depend on a release tag through `bindings/rust`; no Go,
Node, Python, Swift or C consumer exists. Untested templates still need upkeep and can mislead readers.

## Decision

1. Remove `bindings/go` (with its `scanner.c` copy), `bindings/c`, `bindings/node`, `bindings/python`,
   `bindings/swift`, `go.mod`, `go.sum`, `CMakeLists.txt`, `Makefile`, `Package.swift`, `Package.resolved`,
   `binding.gyp`, `setup.py` and `pyproject.toml`. `tree-sitter.json` enables only `rust`.
2. Keep `package.json` for the pinned `tree-sitter-cli`, ESLint and the scripts, without binding-only fields.
3. Remove `oracle/discover`, the case-discovery tool that needed the Go binding. It stays in the history (tag v4.4.0).
   The oracle cases, verdicts, generators and the Rust replay (`tests/oracle.rs`) stay.
4. The grammar name `javascript`, the C symbol `tree_sitter_javascript`, `src/`, `queries/` and the ABI policy are
   unchanged. Trees are identical (PATCH-class work).

## Consequences

- A binding for another language must be restored from the history and tested by the person who needs it.
- Older ADRs and the CHANGELOG keep their text about the removed files as history.
