//! Replays the oracle's verdicts (oracle/verdicts.json) against this grammar through the tree-sitter API.
//!
//! Run it with `cargo test --test oracle -- --nocapture` to see every case, one line each: status, verdict, id,
//! report. A case is registered only when the grammar already agrees with
//! its verdict, so there is no expected-failure list. See oracle/README.md.

use serde_json::{Map, Value};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap, HashSet};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

fn sum(b: &[u8]) -> String {
    format!("{:x}", Sha256::digest(b))
}

// ---- cases and verdict inputs -------------------------------------------------------------------------------------

/// One record of oracle/cases.jsonl.
#[derive(Default, Clone)]
struct Case {
    id: String,
    sha256: String,
    source: String,
    source_type: String,
    /// accept cases: "s-e:kind", the deepest node covering bytes [s,e) has this kind
    expect: Vec<String>,
    /// syntax cases: decided error position, a UTF-8 byte offset
    error_at: Option<i64>,
    /// early and disagree cases: why the case is outside every gate
    reason: String,
}

/// The five committed files the replay cross-checks.
#[derive(Clone)]
struct Files {
    cases: String,
    verdicts: String,
    runner: String,
    lock: String,
    package: String,
}

fn oracle_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("oracle")
}

fn read_files() -> Files {
    let read =
        |f: &str| fs::read_to_string(oracle_dir().join(f)).unwrap_or_else(|e| panic!("{f}: {e}"));
    Files {
        cases: read("cases.jsonl"),
        verdicts: read("verdicts.json"),
        runner: read("run.mjs"),
        lock: read("package-lock.json"),
        package: read("package.json"),
    }
}

/// verdicts.json meta.tools key and npm package of the two tools of the consensus.
const PINNED_TOOLS: [(&str, &str); 2] = [("babel", "@babel/parser"), ("oxc", "oxc-parser")];

const CASE_FIELDS: [&str; 7] = [
    "id",
    "sha256",
    "source",
    "sourceType",
    "expect",
    "errorAt",
    "reason",
];

fn jstr<'a>(v: &'a Value, key: &str) -> &'a str {
    v.get(key).and_then(Value::as_str).unwrap_or("")
}

fn consensus(babel: &str, oxc: &str) -> String {
    if babel == oxc {
        babel.to_string()
    } else {
        "disagree".to_string()
    }
}

fn valid_class(c: &str) -> bool {
    matches!(c, "accept" | "syntax" | "early")
}

fn parse_case(line: &str) -> Result<Case, String> {
    if !line.starts_with('{') {
        return Err("not a JSON object".into());
    }
    // from_str rejects a second JSON value or trailing bytes after the record.
    let v: Value = serde_json::from_str(line).map_err(|e| e.to_string())?;
    let m: &Map<String, Value> = v.as_object().ok_or("not a JSON object")?;
    if let Some(k) = m.keys().find(|k| !CASE_FIELDS.contains(&k.as_str())) {
        return Err(format!("unknown field {k:?}"));
    }
    let text = |k: &str| match m.get(k) {
        None | Some(Value::Null) => Ok(String::new()),
        Some(Value::String(s)) => Ok(s.clone()),
        Some(_) => Err(format!("field {k:?} must be a string")),
    };
    let expect = match m.get("expect") {
        None | Some(Value::Null) => vec![],
        Some(Value::Array(a)) => a
            .iter()
            .map(|e| {
                e.as_str()
                    .map(str::to_string)
                    .ok_or("expect entries must be strings".to_string())
            })
            .collect::<Result<_, _>>()?,
        Some(_) => return Err("field \"expect\" must be an array".into()),
    };
    let error_at = match m.get("errorAt") {
        None | Some(Value::Null) => None,
        Some(n) => Some(n.as_i64().ok_or("field \"errorAt\" must be an integer")?),
    };
    Ok(Case {
        id: text("id")?,
        sha256: text("sha256")?,
        source: text("source")?,
        source_type: text("sourceType")?,
        expect,
        error_at,
        reason: text("reason")?,
    })
}

struct Loaded {
    cases: Vec<Case>,
    verdicts: HashMap<String, String>,
    /// inconsistent inputs
    problems: Vec<String>,
}

/// load reads and cross-checks every input. Err is a malformed file; problems are inconsistent inputs.
fn load(f: &Files) -> Result<Loaded, String> {
    let vf: Value = serde_json::from_str(&f.verdicts).map_err(|e| format!("verdicts.json: {e}"))?;
    let lock: Value =
        serde_json::from_str(&f.lock).map_err(|e| format!("package-lock.json: {e}"))?;
    let pkg: Value = serde_json::from_str(&f.package).map_err(|e| format!("package.json: {e}"))?;
    let mut problems: Vec<String> = vec![];
    let mut bad = |s: String| problems.push(s);
    let meta = vf.get("meta").cloned().unwrap_or(Value::Null);

    let (format, encoding) = (
        meta.get("format").and_then(Value::as_i64).unwrap_or(0),
        jstr(&meta, "encoding"),
    );
    if format != 1 || encoding != "utf-8" {
        bad(format!(
            "verdicts.json: unsupported format {format} / encoding {encoding:?}"
        ));
    }
    let cases_sum = sum(f.cases.as_bytes());
    if jstr(&meta, "cases_sha256") != cases_sum {
        bad(format!(
            "verdicts.json was made from other cases (cases_sha256 {}, cases.jsonl {cases_sum})",
            jstr(&meta, "cases_sha256")
        ));
    }
    let runner_sum = sum(f.runner.as_bytes());
    if jstr(&meta, "runner_sha256") != runner_sum {
        bad(format!(
            "verdicts.json was made by another runner (runner_sha256 {}, run.mjs {runner_sum})",
            jstr(&meta, "runner_sha256")
        ));
    }
    // Exactly the two pinned tools, each equal in verdicts.json, package.json (an exact pin) and package-lock.json.
    let tools = meta
        .get("tools")
        .and_then(Value::as_object)
        .cloned()
        .unwrap_or_default();
    if tools.len() != PINNED_TOOLS.len() {
        bad(format!(
            "verdicts.json must list exactly the tools babel and oxc, it lists {}",
            tools.len()
        ));
    }
    for (key, name) in PINNED_TOOLS {
        let t = tools.get(key).unwrap_or(&Value::Null);
        if jstr(t, "package") != name {
            bad(format!(
                "verdicts.json: tool {key} must be {name}, found {:?}",
                jstr(t, "package")
            ));
            continue;
        }
        let e = lock
            .get("packages")
            .and_then(|p| p.get(format!("node_modules/{name}")))
            .unwrap_or(&Value::Null);
        let pin = pkg
            .get("dependencies")
            .and_then(|d| d.get(name))
            .and_then(Value::as_str)
            .unwrap_or("");
        let (version, integrity) = (jstr(t, "version"), jstr(t, "integrity"));
        if version.is_empty()
            || integrity.is_empty()
            || jstr(e, "version") != version
            || jstr(e, "integrity") != integrity
            || pin != version
        {
            bad(format!(
                "tool {key} drifted: verdicts have {name} {version} {integrity}, package-lock.json has {:?} {:?}, package.json pins {pin:?}",
                jstr(e, "version"),
                jstr(e, "integrity")
            ));
        }
    }

    let results = vf
        .get("results")
        .and_then(Value::as_array)
        .cloned()
        .unwrap_or_default();
    let mut by_id: HashMap<String, usize> = HashMap::new();
    for (i, r) in results.iter().enumerate() {
        if by_id.insert(jstr(r, "id").to_string(), i).is_some() {
            bad(format!("verdicts.json: duplicate id {}", jstr(r, "id")));
        }
    }

    // One record per line, read to the end: a line that is not exactly one JSON object is an error.
    let mut cases = vec![];
    let mut verdicts = HashMap::new();
    let mut seen: HashSet<String> = HashSet::new();
    for (n, line) in f.cases.split('\n').enumerate() {
        let line = line.trim();
        if line.is_empty() {
            continue;
        }
        let mut c = parse_case(line).map_err(|e| format!("cases.jsonl line {}: {e}", n + 1))?;
        if c.source_type.is_empty() {
            c.source_type = "module".into();
        }
        if c.source_type != "module" && c.source_type != "script" {
            bad(format!(
                "{}: sourceType must be module or script, found {:?}",
                c.id, c.source_type
            ));
        }
        if c.id.is_empty() || !seen.insert(c.id.clone()) {
            bad(format!("cases.jsonl: empty or duplicate id {:?}", c.id));
        }
        if c.sha256 != sum(c.source.as_bytes()) {
            bad(format!("{}: sha256 does not match source", c.id));
        }
        let found = by_id.get(&c.id).map(|&i| &results[i]);
        match found {
            None => bad(format!("{}: no verdict", c.id)),
            Some(r) if jstr(r, "sha256") != c.sha256 || jstr(r, "sourceType") != c.source_type => {
                bad(format!(
                    "{}: verdict made from other bytes or another sourceType",
                    c.id
                ))
            }
            _ => {}
        }
        let ok = found.is_some();
        let mut v = String::new();
        if let Some(r) = found {
            v = jstr(r, "verdict").to_string();
            let null = Value::Null;
            let (b, o) = (
                jstr(r.get("babel").unwrap_or(&null), "class"),
                jstr(r.get("oxc").unwrap_or(&null), "class"),
            );
            if !valid_class(b) || !valid_class(o) {
                bad(format!(
                    "{}: unknown tool class (babel {b:?}, oxc {o:?})",
                    c.id
                ));
            } else if v != consensus(b, o) {
                bad(format!(
                    "{}: verdict {v:?}, but babel {b} and oxc {o} give {}",
                    c.id,
                    consensus(b, o)
                ));
            }
        }
        verdicts.insert(c.id.clone(), v.clone());
        for e in &c.expect {
            if let Err(err) = parse_expect(e) {
                bad(format!("{}: {err}", c.id));
            }
        }
        if ok && !matches!(v.as_str(), "accept" | "syntax" | "early" | "disagree") {
            bad(format!("{}: unknown verdict {v:?}", c.id));
        }
        if !c.expect.is_empty() && v != "accept" {
            bad(format!(
                "{}: expect only fits an accept verdict (verdict {v})",
                c.id
            ));
        }
        if c.error_at.is_some() != (v == "syntax") && ok {
            bad(format!(
                "{}: errorAt is required for, and only fits, a syntax verdict (verdict {v})",
                c.id
            ));
        }
        if let Some(at) = c.error_at {
            if at < 0 || at as usize > c.source.len() {
                bad(format!(
                    "{}: errorAt {at} is outside the source ({} bytes)",
                    c.id,
                    c.source.len()
                ));
            }
        }
        if (v == "early" || v == "disagree") && c.reason.is_empty() {
            bad(format!("{}: a {v} case needs a reason", c.id));
        }
        cases.push(c);
    }
    if cases.is_empty() {
        bad("cases.jsonl has no cases: nothing to judge".into());
    }
    for id in by_id.keys() {
        if !seen.contains(id) {
            bad(format!(
                "verdicts.json has {id}, which cases.jsonl does not"
            ));
        }
    }
    problems.sort();
    Ok(Loaded {
        cases,
        verdicts,
        problems,
    })
}

// ---- judging a tree -----------------------------------------------------------------------------------------------

/// One tree node in document (preorder) order.
#[derive(Clone, Default)]
struct Node {
    kind: String,
    start: usize,
    end: usize,
    depth: usize,
    leaf: bool,
    err: bool, // kind ERROR
    missing: bool,
}

/// The tree-sitter API's judgement of one parse.
#[derive(Default, Debug)]
struct Report {
    root_has_error: bool,
    errors: usize,     // ERROR nodes
    missing: usize,    // MISSING nodes
    zero_width: usize, // zero-width nodes other than MISSING
    /// first byte outside every leaf and not a gap character, None when the input is covered
    first_uncovered: Option<usize>,
    first: String,
}

impl Report {
    /// Clean means the tree is a faithful parse: no error of any kind, no zero-width node, every byte covered.
    fn clean(&self) -> bool {
        !self.has_error() && self.zero_width == 0 && self.first_uncovered.is_none()
    }
    fn has_error(&self) -> bool {
        self.root_has_error || self.errors > 0 || self.missing > 0
    }
}

impl std::fmt::Display for Report {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        if self.clean() {
            write!(f, "clean")
        } else if self.has_error() {
            write!(f, "error {}", self.first)
        } else {
            write!(f, "defect {}", self.first)
        }
    }
}

/// Lists the tree in document order with depths, through the API (child by index sees extras and anonymous nodes).
fn flatten(root: tree_sitter::Node) -> Vec<Node> {
    fn walk(n: tree_sitter::Node, depth: usize, out: &mut Vec<Node>) {
        out.push(Node {
            kind: n.kind().to_string(),
            start: n.start_byte(),
            end: n.end_byte(),
            depth,
            leaf: n.child_count() == 0,
            err: n.is_error(),
            missing: n.is_missing(),
        });
        for i in 0..n.child_count() {
            walk(n.child(i).expect("child in range"), depth + 1, out);
        }
    }
    let mut out = vec![];
    walk(root, 0, &mut out);
    out
}

/// Decodes the rune at the start of b like Go's utf8.DecodeRune: an invalid sequence is (None, 1).
fn decode(b: &[u8]) -> (Option<char>, usize) {
    let len = match b[0] {
        0x00..=0x7f => 1,
        0xc2..=0xdf => 2,
        0xe0..=0xef => 3,
        0xf0..=0xf4 => 4,
        _ => return (None, 1),
    };
    match b.get(..len).and_then(|s| std::str::from_utf8(s).ok()) {
        Some(s) => (s.chars().next(), len),
        None => (None, 1),
    }
}

/// Whether a rune may sit between tokens without belonging to a node: Unicode White_Space plus the zero-width
/// characters of grammar.js extras (U+FEFF, U+200B, U+2060).
fn is_gap(r: char) -> bool {
    r.is_whitespace() || matches!(r, '\u{feff}' | '\u{200b}' | '\u{2060}')
}

/// First non-gap byte of b (offset by base), or None.
fn first_non_gap(b: &[u8], base: usize) -> Option<usize> {
    let mut i = 0;
    while i < b.len() {
        let (r, size) = decode(&b[i..]);
        if !r.is_some_and(is_gap) {
            return Some(base + i);
        }
        i += size;
    }
    None
}

fn only_gap(b: &[u8]) -> bool {
    first_non_gap(b, 0).is_none()
}

/// The first byte that lies outside every leaf (MISSING leaves cover nothing) and is not a gap character.
/// Leaves are in document order, so one pass is enough.
fn first_uncovered(nodes: &[Node], src: &[u8]) -> Option<usize> {
    let mut pos = 0;
    for n in nodes {
        if !n.leaf || n.missing || n.start == n.end {
            continue;
        }
        if n.start < pos {
            return Some(n.start); // leaves overlap: the tree is not a partition of the input
        }
        if let Some(i) = first_non_gap(&src[pos..n.start], pos) {
            return Some(i);
        }
        pos = n.end;
    }
    first_non_gap(&src[pos..], pos)
}

/// Judges a flattened tree. The CLI's parse summary is never used: it can call a tree with ERROR or only
/// zero-width nodes a success.
fn analyze(nodes: &[Node], root_has_error: bool, src: &[u8]) -> Report {
    let mut r = Report {
        root_has_error,
        first_uncovered: first_uncovered(nodes, src),
        ..Default::default()
    };
    let problem = |r: &mut Report, what: &str, n: &Node| {
        if r.first.is_empty() {
            r.first = format!("{what} {} [{},{})", n.kind, n.start, n.end);
        }
    };
    for n in nodes {
        if n.err {
            r.errors += 1;
            problem(&mut r, "ERROR", n);
        } else if n.missing {
            r.missing += 1;
            problem(&mut r, "MISSING", n);
        } else if n.start == n.end && n.depth > 0 {
            // an empty program is a zero-width root, not a defect
            r.zero_width += 1;
            problem(&mut r, "zero-width", n);
        }
    }
    if r.first.is_empty() && root_has_error {
        r.first = "root has_error without an ERROR or MISSING node".into();
    }
    if r.first.is_empty() {
        if let Some(i) = r.first_uncovered {
            r.first = format!("uncovered byte {i}");
        }
    }
    r
}

/// Splits "s-e:kind".
fn parse_expect(e: &str) -> Result<(usize, usize, String), String> {
    let bad = || format!("bad expect entry {e:?} (want s-e:kind)");
    let (span, kind) = e.split_once(':').ok_or_else(bad)?;
    let (a, b) = span.split_once('-').ok_or_else(bad)?;
    let (start, end) = (
        a.parse::<usize>().map_err(|_| bad())?,
        b.parse::<usize>().map_err(|_| bad())?,
    );
    if kind.is_empty() || end < start {
        return Err(bad());
    }
    Ok((start, end, kind.to_string()))
}

/// The kind of the deepest node covering bytes [start,end), the first one in document order among equals, or ""
/// when none covers it.
fn deepest(nodes: &[Node], start: usize, end: usize) -> String {
    let mut best: Option<usize> = None;
    let mut kind = "";
    for n in nodes {
        if n.start <= start && n.end >= end && best.is_none_or(|d| n.depth > d) {
            best = Some(n.depth);
            kind = &n.kind;
        }
    }
    kind.to_string()
}

/// The "decided position" rule for a syntax case. A problem node (ERROR or MISSING) holds the byte offset at when it
/// starts at or before at and either contains it (end >= at) or ends before it with only gap characters in between:
/// recovery often leaves the ERROR or MISSING node on the last good token while the oracle names the next token.
fn error_at_holds(nodes: &[Node], src: &[u8], at: usize) -> bool {
    nodes.iter().any(|n| {
        (n.err || n.missing) && n.start <= at && (at <= n.end || only_gap(&src[n.end..at]))
    })
}

/// Compares one tree with the verdict class. accept and syntax cases gate; early and disagree cases are recorded
/// only. Returns the differences, empty when the case is consistent.
fn check(c: &Case, verdict: &str, nodes: &[Node], r: &Report) -> Vec<String> {
    let mut diffs = vec![];
    match verdict {
        "accept" => {
            if r.has_error() {
                diffs.push(format!(
                    "accepted by the oracle but the tree has an error: {r}"
                ));
            } else if !r.clean() {
                diffs.push(format!(
                    "accepted by the oracle but the tree is not faithful: {r}"
                ));
            }
            for e in &c.expect {
                let (s, en, kind) = parse_expect(e).expect("expect entries are validated by load");
                let got = deepest(nodes, s, en);
                if got != kind {
                    diffs.push(format!("expect {e}: deepest node is {got:?}"));
                }
            }
        }
        "syntax" => {
            let at = c.error_at.expect("errorAt is validated by load") as usize;
            if !r.has_error() {
                diffs.push(format!(
                    "rejected by the oracle as syntax but the tree is {r}"
                ));
            } else if !error_at_holds(nodes, c.source.as_bytes(), at) {
                diffs.push(format!(
                    "no ERROR or MISSING node holds byte {at} (first problem: {})",
                    r.first
                ));
            }
        }
        _ => {}
    }
    diffs
}

fn parse(src: &str) -> (Vec<Node>, Report) {
    let mut parser = tree_sitter::Parser::new();
    parser
        .set_language(&tree_sitter_javascript::LANGUAGE.into())
        .expect("load the grammar");
    let tree = parser.parse(src, None).expect("parse returned no tree");
    let nodes = flatten(tree.root_node());
    let r = analyze(&nodes, tree.root_node().has_error(), src.as_bytes());
    (nodes, r)
}

// ---- the replay ---------------------------------------------------------------------------------------------------

#[test]
fn replay_verdicts_against_the_grammar() {
    let l = load(&read_files()).unwrap_or_else(|e| panic!("{e}"));
    assert!(
        l.problems.is_empty(),
        "INCONSISTENT INPUTS:\n  {}",
        l.problems.join("\n  ")
    );

    let mut differ = vec![];
    let mut tally: BTreeMap<String, usize> = BTreeMap::new();
    for c in &l.cases {
        let (nodes, r) = parse(&c.source);
        let v = &l.verdicts[&c.id];
        let diffs = check(c, v, &nodes, &r);
        let status = if !diffs.is_empty() {
            differ.extend(diffs.iter().map(|d| format!("{}: {d}", c.id)));
            "DIFF"
        } else if v == "early" || v == "disagree" {
            "info" // recorded, excluded from every gate
        } else {
            "ok"
        };
        *tally.entry(format!("{v} {status}")).or_default() += 1;
        println!("{status:<4} {v:<8} {}  {r}", c.id);
        // ORACLE_TREE=<id substring> also prints those cases' trees with byte ranges, for writing expect entries.
        if std::env::var("ORACLE_TREE").is_ok_and(|s| c.id.contains(&s)) {
            for n in &nodes {
                println!(
                    "     {:indent$}{} {}-{}",
                    "",
                    n.kind,
                    n.start,
                    n.end,
                    indent = 2 * n.depth
                );
            }
        }
    }
    let counts: String = tally.iter().map(|(k, n)| format!(" [{k} {n}]")).collect();
    println!("\n{} cases:{counts}", l.cases.len());
    assert!(
        differ.is_empty(),
        "RESULTS DIFFER:\n  {}",
        differ.join("\n  ")
    );
}

// ---- self-tests of the judging logic ------------------------------------------------------------------------------

fn case(source: &str) -> Case {
    Case {
        source: source.into(),
        ..Default::default()
    }
}

#[test]
fn clean_tree_and_expect() {
    let src = "a?.delete(b)";
    let (nodes, r) = parse(src);
    assert!(r.clean(), "want a clean tree, got {r}");
    assert_eq!(deepest(&nodes, 3, 9), "property_identifier");
    let ok = Case {
        expect: vec!["3-9:property_identifier".into()],
        ..case(src)
    };
    assert!(check(&ok, "accept", &nodes, &r).is_empty());
    let flipped = Case {
        expect: vec!["3-9:identifier".into()],
        ..case(src)
    };
    assert_eq!(
        check(&flipped, "accept", &nodes, &r).len(),
        1,
        "a flipped expectation must differ"
    );
}

#[test]
fn accepted_and_error_is_refused() {
    let (nodes, r) = parse("a?.;");
    assert!(r.has_error(), "want an error tree, got {r}");
    let d = check(&case("a?.;"), "accept", &nodes, &r);
    assert!(
        d.len() == 1 && d[0].contains("accepted by the oracle but the tree has an error"),
        "an accepted case with an error tree must differ, got {d:?}"
    );
}

#[test]
fn syntax_position() {
    let src = "a?.;";
    let (nodes, r) = parse(src);
    let at = |n: i64| {
        check(
            &Case {
                error_at: Some(n),
                ..case(src)
            },
            "syntax",
            &nodes,
            &r,
        )
    };
    assert!(
        at(3).is_empty(),
        "errorAt 3 should hold: ERROR [1,3) ends where the offending token starts"
    );
    assert_eq!(at(0).len(), 1, "errorAt 0 is before the ERROR node");
    // a clean tree for a syntax verdict differs
    let (cn, cr) = parse("a?.b;");
    let c = Case {
        error_at: Some(3),
        ..case("a?.b;")
    };
    assert_eq!(
        check(&c, "syntax", &cn, &cr).len(),
        1,
        "a clean tree for a syntax verdict must differ"
    );
}

#[test]
fn error_at_across_whitespace() {
    // ERROR ends at 9 ("using ="), the oracle names the next token at 10: only whitespace in between.
    let nodes = [Node {
        kind: "ERROR".into(),
        start: 2,
        end: 9,
        err: true,
        leaf: true,
        ..Default::default()
    }];
    assert!(
        error_at_holds(&nodes, b"{ using = ; }", 10),
        "whitespace between the ERROR end and the offset is tolerated"
    );
    assert!(
        !error_at_holds(&nodes, b"{ using =x; }", 10),
        "a non-whitespace byte in between is not tolerated"
    );
}

#[test]
fn coverage_and_zero_width() {
    let src = b"a  ;";
    let leaf = |k: &str, s, e| Node {
        kind: k.into(),
        start: s,
        end: e,
        depth: 1,
        leaf: true,
        ..Default::default()
    };
    let root = Node {
        kind: "program".into(),
        start: 0,
        end: 4,
        ..Default::default()
    };
    let with = |mid: Vec<Node>, has_error: bool| {
        let mut nodes = vec![root.clone()];
        nodes.extend(mid);
        analyze(&nodes, has_error, src)
    };
    let r = with(vec![leaf("identifier", 0, 1), leaf(";", 3, 4)], false);
    assert!(r.clean(), "whitespace gaps are covered: {r}");
    let r = with(vec![leaf("identifier", 0, 1)], false);
    assert!(
        r.first_uncovered == Some(3) && !r.clean(),
        "the uncovered ';' must be found: {r:?}"
    );
    let r = with(
        vec![leaf("identifier", 0, 1), leaf("x", 1, 1), leaf(";", 3, 4)],
        false,
    );
    assert!(
        r.zero_width == 1 && !r.clean(),
        "a zero-width node must be reported: {r:?}"
    );
    let mut miss = leaf(")", 1, 1);
    miss.missing = true;
    let r = with(vec![leaf("identifier", 0, 1), miss, leaf(";", 3, 4)], true);
    assert!(
        r.missing == 1 && r.zero_width == 0 && r.has_error(),
        "a MISSING node counts once, as missing: {r:?}"
    );
}

#[test]
fn early_and_disagree_do_not_gate() {
    let (nodes, r) = parse("a?.;");
    for v in ["early", "disagree"] {
        let c = Case {
            reason: "x".into(),
            ..case("a?.;")
        };
        assert!(check(&c, v, &nodes, &r).is_empty(), "{v} must not gate");
    }
}

#[test]
fn parse_expect_entries() {
    for bad in ["", "3-9", "9-3:x", "a-b:x", "3-9:", "-1-4:x"] {
        assert!(parse_expect(bad).is_err(), "{bad:?} should be rejected");
    }
    assert_eq!(
        parse_expect("3-9:property_identifier"),
        Ok((3, 9, "property_identifier".to_string()))
    );
}

#[test]
fn whitespace_only_input_is_faithful() {
    for src in ["", " ", " \n\t\n"] {
        let (_, r) = parse(src);
        assert!(r.clean(), "{src:?}: want a clean tree, got {r}");
    }
}

// ---- self-tests of the input checks -------------------------------------------------------------------------------

/// Replaces the first occurrence of from, and fails when there is none, so a stale mutation cannot pass unnoticed.
fn replace1(s: &str, from: &str, to: &str) -> String {
    assert!(s.contains(from), "mutation anchor not found: {from}");
    s.replacen(from, to, 1)
}

/// A mutable copy of the committed oracle inputs.
struct Copy {
    files: Files,
    verdicts: Value, // decoded verdicts.json, written back by loaded
}

impl Copy {
    fn new() -> Copy {
        let files = read_files();
        let verdicts = serde_json::from_str(&files.verdicts).unwrap();
        Copy { files, verdicts }
    }
    fn tools(&mut self) -> &mut Map<String, Value> {
        self.verdicts["meta"]["tools"].as_object_mut().unwrap()
    }
    fn result(&mut self, id: &str) -> &mut Value {
        let results = self.verdicts["results"].as_array_mut().unwrap();
        results
            .iter_mut()
            .find(|r| r["id"] == id)
            .unwrap_or_else(|| panic!("no result {id}"))
    }
    /// Rewrites the record of one case in cases.jsonl.
    fn edit_case(&mut self, id: &str, edit: impl FnOnce(&mut Map<String, Value>)) {
        let mut lines: Vec<String> = self
            .files
            .cases
            .trim_end_matches('\n')
            .split('\n')
            .map(String::from)
            .collect();
        for l in lines.iter_mut() {
            let mut m: Map<String, Value> = serde_json::from_str(l).unwrap();
            if m["id"] == id {
                edit(&mut m);
                *l = serde_json::to_string(&m).unwrap();
                self.files.cases = lines.join("\n") + "\n";
                return;
            }
        }
        panic!("no case {id}");
    }
    /// Keeps cases_sha256 equal to the (possibly changed) cases.jsonl so that only the intended inconsistency is left.
    fn loaded(mut self) -> Result<Loaded, String> {
        let sha = sum(self.files.cases.as_bytes());
        self.verdicts["meta"]["cases_sha256"] = Value::String(sha);
        self.files.verdicts = serde_json::to_string(&self.verdicts).unwrap();
        load(&self.files)
    }
}

#[test]
fn load_accepts_the_committed_oracle() {
    let l = Copy::new().loaded().unwrap_or_else(|e| panic!("{e}"));
    assert!(
        l.problems.is_empty() && !l.cases.is_empty(),
        "the committed oracle must be consistent: {:?}",
        l.problems
    );
}

/// Breaks one thing at a time; every one must be refused (exit 2 of the former replay).
#[test]
fn load_refuses_inconsistent_inputs() {
    type Mutation = Box<dyn Fn(&mut Copy)>;
    let broken: Vec<(&str, Mutation)> = vec![
        (
            "a case's source changed (sha256 mismatch)",
            Box::new(|o| {
                o.files.cases = replace1(
                    &o.files.cases,
                    r#""source":"a?.delete(b)""#,
                    r#""source":"a?.delete(c)""#,
                )
            }),
        ),
        (
            "another runner",
            Box::new(|o| o.files.runner += "// changed\n"),
        ),
        (
            "lockfile version drift",
            Box::new(|o| {
                o.files.lock = replace1(
                    &o.files.lock,
                    "\"node_modules/oxc-parser\": {\n      \"version\": \"0.159.0\"",
                    "\"node_modules/oxc-parser\": {\n      \"version\": \"0.159.1\"",
                )
            }),
        ),
        (
            "package.json pin differs from meta and lockfile",
            Box::new(|o| {
                o.files.package = replace1(
                    &o.files.package,
                    r#""oxc-parser": "0.159.0""#,
                    r#""oxc-parser": "0.159.1""#,
                )
            }),
        ),
        (
            "package.json range instead of an exact pin",
            Box::new(|o| {
                o.files.package = replace1(
                    &o.files.package,
                    r#""@babel/parser": "8.1.2""#,
                    r#""@babel/parser": "^8.1.2""#,
                )
            }),
        ),
        (
            "a tool missing from meta",
            Box::new(|o| {
                o.tools().remove("oxc");
            }),
        ),
        (
            "an unknown tool in meta",
            Box::new(|o| {
                let oxc = o.tools()["oxc"].clone();
                o.tools().insert("acorn".into(), oxc);
            }),
        ),
        (
            "a tool's package renamed in meta",
            Box::new(|o| o.tools()["oxc"]["package"] = "acorn".into()),
        ),
        (
            "a consensus verdict that its sub-results do not give",
            Box::new(|o| {
                // j2/reject-no-name is syntax in both tools; relabel it disagree and make the case fit that label
                o.result("j2/reject-no-name")["verdict"] = "disagree".into();
                o.edit_case("j2/reject-no-name", |m| {
                    m.remove("errorAt");
                    m.insert("reason".into(), "x".into());
                });
            }),
        ),
        (
            "an unknown class in a sub-result",
            Box::new(|o| o.result("j2/reject-no-name")["babel"]["class"] = "bogus".into()),
        ),
        (
            "trailing bytes after the JSONL",
            Box::new(|o| o.files.cases += "]\n"),
        ),
        (
            "a record that is not an object",
            Box::new(|o| o.files.cases += "null\n"),
        ),
        (
            "two records on one line",
            Box::new(|o| {
                let (first, rest) = o.files.cases.split_once('\n').unwrap();
                o.files.cases = format!("{first}{first}\n{rest}");
            }),
        ),
        (
            "an invalid sourceType",
            Box::new(|o| {
                o.edit_case("j2/optchain-delete-call", |m| {
                    m.insert("sourceType".into(), "bogus".into());
                });
                o.result("j2/optchain-delete-call")["sourceType"] = "bogus".into();
            }),
        ),
        (
            "an empty case set",
            Box::new(|o| {
                o.files.cases = String::new();
                o.verdicts["results"] = Value::Array(vec![]);
            }),
        ),
    ];
    for (name, mutate) in broken {
        let mut o = Copy::new();
        mutate(&mut o);
        if let Ok(l) = o.loaded() {
            assert!(
                !l.problems.is_empty(),
                "{name}: want an error or inconsistent-input problems, got none"
            );
        }
    }
}

/// Runs the real run.mjs on bad case files: exit 2, nothing written. Needs node and `npm ci` in oracle/ (CI does that on Linux).
#[test]
fn runner_refuses_malformed_cases() {
    let dir = oracle_dir();
    let node_ok = Command::new("node")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !node_ok || !dir.join("node_modules").is_dir() {
        eprintln!("skipped: node or oracle/node_modules is missing");
        return;
    }
    let good = fs::read_to_string(dir.join("cases.jsonl")).unwrap();
    let ok_sha = sum(b"a");
    let bad = [
        ("a null record", format!("{good}null\n")),
        ("an array record", format!("{good}[1]\n")),
        ("an empty case set", String::new()),
        ("a blank-only file", "\n\n".to_string()),
        ("an invalid sourceType", format!("{{\"id\":\"x\",\"sha256\":\"{ok_sha}\",\"source\":\"a\",\"sourceType\":\"bogus\"}}\n")),
    ];
    let tmp = std::env::temp_dir().join(format!("oracle-runner-{}", std::process::id()));
    fs::create_dir_all(&tmp).unwrap();
    for (name, content) in bad {
        let (cases, out) = (tmp.join("cases.jsonl"), tmp.join("verdicts.json"));
        let _ = fs::remove_file(&out);
        fs::write(&cases, content).unwrap();
        let o = Command::new("node")
            .arg(dir.join("run.mjs"))
            .arg("--cases")
            .arg(&cases)
            .arg("--out")
            .arg(&out)
            .output()
            .unwrap();
        assert_eq!(
            o.status.code(),
            Some(2),
            "{name}: want exit 2 (stderr: {})",
            String::from_utf8_lossy(&o.stderr)
        );
        assert!(!out.exists(), "{name}: a verdict file was written");
    }
    let _ = fs::remove_dir_all(&tmp);
}
