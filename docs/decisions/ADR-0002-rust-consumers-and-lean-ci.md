# ADR-0002: Serve Rust consumers and simplify CI and the oracle

- Status: accepted (owner decision, 2026-12-02); the untested binding templates of decision 3 were removed by ADR-0003
- Date: 2026-12-02

## Context

ADR-0001 continued this grammar for `go-treesitter`, a CGO-free Go library that pinned it. go-treesitter is now frozen
at v1.0.0 on its old pins, so it takes no pin move from this repository and nothing here needs to serve it any more.

The consumers are now the owner's Rust programs. They use the `tree-sitter` crate 0.27 and depend on this repository
by git tag. The repository carried a lot of machinery for go-treesitter and for other binding languages. The owner
wants less to maintain without losing the checks that protect grammar quality.

## Decision

1. The consumers are Rust programs that depend on a release tag of this repository (`tree-sitter-javascript = { git
   = ..., tag = "vX.Y.Z" }`). Releases stay annotated tags with a GitHub Release without binaries. No registry
   publishing. The README's "Using from Rust" section records how to depend on a tag and the C symbol clash with the
   upstream crate (one of the two crates must be in the dependency graph, not both).
2. go-treesitter is frozen at v1.0.0 on its old pins. Governance that existed for it is removed from `AGENTS.md`: the
   pin-move procedure and the rules that cited its ADRs and patch records. The scanner fix it carried stays in
   `src/scanner.c`. Text of earlier ADRs, the CHANGELOG and the migration guide that mentions go-treesitter is
   historical and stays.
3. CI keeps what protects the grammar: the generated-source check (CLI pin, no optimize-off pragmas), `tree-sitter
   test`, `cargo test` on Linux, Windows and macOS, the examples parse, fuzz, lint, the node-types snapshot, and the
   version, ABI and name agreement (`tests/manifests.rs`). CI drops the Swift, Go, Node and Python binding test jobs and
   steps (the binding template files stay, untested by CI), the cross-platform tree dump and compare jobs, the
   parse-instruction (Callgrind) benchmark job and the parser-cost report. The closed performance decision of v4.4.0
   stands.
4. The oracle keeps its case data, verdict files and verdict generators (Babel and oxc). The generators run manually,
   and the CI job that regenerates verdicts is `workflow_dispatch` only. The replay of the verdicts against the grammar
   is a Rust integration test (`tests/oracle.rs`) that `cargo test` runs, with the self-tests of the Go replay ported.
   Before the Go replay was deleted, both replays judged the same 3,064 cases and gave byte-identical per-case
   outcomes (`accept ok 2946`, `syntax ok 102`, `disagree info 10`, `early info 6`). The Go replay and the N-of-M
   input snapshot (used only by the removed jobs) are removed.

## Consequences

- A regression that only a Go, Node, Python or Swift binding would show is no longer caught by CI. Those bindings are
  templates, not supported products.
- Cargo fetches the full history of a git dependency, so removing files does not shrink what consumers download. This
  change reduces maintenance only.
- The tools removed here stay in the history (tag v4.4.0) if a comparison between commits is needed again. Until then,
  trees are compared with `tree-sitter parse`.
- Release versions, the SemVer rules and the ABI policy of ADR-0001 are unchanged. This is PATCH-class work: trees are
  identical.
