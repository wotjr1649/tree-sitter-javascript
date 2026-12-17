# AGENTS.md — tree-sitter-javascript

Owner-maintained JavaScript grammar continued independently from `tree-sitter/tree-sitter-javascript`. See
`docs/decisions/ADR-0001-continue-from-upstream.md` for the baseline. Keep its upstream ref local and upstream tag
fetching disabled. Adopt upstream changes deliberately.

Consumers are Rust programs that depend on a release tag of this repository (ADR-0002).

## Rules

- Source is `grammar.js` and hand-written `src/scanner.c`. `src/parser.c`, `src/grammar.json`, `src/node-types.json`
  and `src/tree_sitter/*.h` are generated. Run the `Verify generated sources` step's generate command in
  `.github/workflows/ci.yml` using the pinned CLI. Commit generated files with the source change. Never edit
  generated files by hand or by post-processing. A generated `parser.c` must not contain the generator's
  optimize-off pragmas (CI checks it).
- The CLI pin is `devDependencies.tree-sitter-cli` in `package.json`. Find the latest stable release with
  `gh release view -R tree-sitter/tree-sitter`. Move the pin in its own PR. Regenerate, compare full CSTs on the
  fixed inputs (`tree-sitter parse` before and after), and record generated-code differences. Use a patch release for identical trees and the SemVer rules
  below for changed trees.
- `src/scanner.c` carries the JSX bare-ampersand fix (origin PR 388). ASCII-only digit checks and the restructured
  quoted-attribute scan (#63) followed, so it no longer equals the origin PR's scanner hunks.
- Releases are `vMAJOR.MINOR.PATCH` annotated tags with a GitHub Release without binaries. Find the latest tag with
  `gh release view -R wotjr1649/tree-sitter-javascript`. Record every release in `CHANGELOG.md` (Keep a Changelog).
  Batch breaking changes into one major release.
  - MAJOR covers removal or renaming of a node kind, field or supertype subtype, or a CST change for valid input
    that the previous release parsed without errors. Add a CHANGELOG entry and migration notes. Valid input is
    accepted by both `@babel/parser` and `oxc-parser` as pinned in `oracle/`.
  - MINOR covers additions, error-to-ok fixes, accepted invalid input becoming an error, changes to recovery CSTs
    for inputs with errors in both versions (`ERROR` and `MISSING` included), incremental-parse fixes that keep fresh
    CSTs and make an incremental parse equal a fresh parse of the same edited input, and tree-identical performance
    work. Record all minor changes in the CHANGELOG.
  - PATCH covers build, tooling and documentation changes and CLI regeneration with identical trees.
- The release PR updates the release version in all manifests and their own lockfile entries, including
  `tree-sitter.json` `metadata.version`, then regenerates `src/` because `src/parser.c` embeds that version.
  Leave release versions unchanged in fix PRs.
- The grammar checks syntax, not early errors (static semantics, e.g. a `using` declaration without an initializer,
  `for (using x;;);`, or an optional chain as an assignment target, `a?.b = 1` (#19)); those are a non-goal and stay
  accepted (owner decisions, 2026-11-19 and 2026-11-22). Grammar restrictions such as `for (using x in o);` or
  `await using` in a non-async function are defects, not early errors (#26).
- Hyphens after a dot in JSX member tag names (e.g. `<A.b-c/>`) are a non-goal and remain syntax errors.
- Known gap: a block-bodied arrow function as the operand of a binary, call, member or conditional expression on the
  same line or inside brackets (`f(() => {} in x)`, `x = () => {} + 1;`) parses without error although Babel and oxc
  reject it; the scanner only ends such an arrow at a line break, and closing the gap needs a `grammar.js` change.
- The generate command reads the ABI from `ci/tree-sitter-abi.txt`. The Rust binding's `tree-sitter` range in
  `Cargo.toml` is its runtime lower bound. Changing the ABI or that lower bound requires owner approval and a major
  release. Only the Rust binding exists (ADR-0003): the Go, Node, Python, Swift and C bindings and their build files
  were removed because the consumers are Rust programs; do not add them back without owner approval. CI tests it with
  `cargo test` on Linux, Windows and macOS; the Rust binding test sets the language on a parser and parses a small
  input.
- Keep the grammar name `javascript` and the C symbol `tree_sitter_javascript`.
- Keep the v4.1.0 external-token names and order throughout 4.x and 5.x because TypeScript vendors them,
  and make any change to either in a major release.
- CI keeps the generated-source check, `tree-sitter test`, `cargo test` (the binding test, the oracle replay in
  `tests/oracle.rs` and the version, ABI and name agreement in `tests/manifests.rs`), the examples parse, fuzz, lint
  and the node-types snapshot. The oracle verdict regeneration is `workflow_dispatch` only.
- A fix starts from a failing case (corpus test or oracle case) and cites its evidence. Existing corpus tests keep
  passing unless the change alters them on purpose and says why.
- Performance work ended with v4.4.0 (owner decision, 2026-11-22). The Linux Callgrind targets (N-of-M at or below 95 %
  of v1.0.0 instructions, npm close to v1.0.0) are closed as not met, and the Callgrind CI job and its input sets are removed. Change `grammar.js` or
  `src/scanner.c` for a defect, a CLI pin move or a downstream need, not for speed; reopening performance work needs
  owner approval.
- Keep every copyright line in `LICENSE` and the attribution in `NOTICE` (MIT).
- Agents prepare branches, commits and pull requests. Every merge, tag, release, publication, repository-setting change
  and deletion needs the owner's separate approval. No registry publishing (npm, crates.io, PyPI).
