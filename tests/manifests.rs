//! Repository guards: version, ABI and manifest agreement. The generated-source and no-optimize-off-pragma checks
//! live in CI (they need the pinned CLI).

use serde_json::Value;
use std::fs;
use std::path::Path;

fn read(path: &str) -> String {
    fs::read_to_string(Path::new(env!("CARGO_MANIFEST_DIR")).join(path))
        .unwrap_or_else(|e| panic!("{path}: {e}"))
}

fn json(path: &str) -> Value {
    serde_json::from_str(&read(path)).unwrap_or_else(|e| panic!("{path}: {e}"))
}

/// The text after prefix on the first line that starts with it, without surrounding quotes.
fn after(text: &str, prefix: &str) -> String {
    let line = text
        .lines()
        .map(str::trim)
        .find(|l| l.starts_with(prefix))
        .unwrap_or_else(|| panic!("no line {prefix:?}"));
    line[prefix.len()..].trim().trim_matches('"').to_string()
}

fn parser_define(parser: &str, name: &str) -> String {
    after(parser, &format!("#define {name} "))
}

#[test]
fn versions_agree() {
    let want = after(&read("Cargo.toml"), "version = ");
    let str_of = |v: &Value| v.as_str().unwrap().to_string();
    let lock = read("Cargo.lock");
    let entry = lock
        .split("name = \"tree-sitter-javascript\"\n")
        .nth(1)
        .expect("Cargo.lock entry");
    let package_lock = json("package-lock.json");
    let parser = read("src/parser.c");
    let parser_version = ["major", "minor", "patch"]
        .map(|p| {
            after(&parser, &format!(".{p}_version = "))
                .trim_end_matches(',')
                .to_string()
        })
        .join(".");
    let got = [
        ("package.json", str_of(&json("package.json")["version"])),
        (
            "tree-sitter.json",
            str_of(&json("tree-sitter.json")["metadata"]["version"]),
        ),
        ("package-lock.json", str_of(&package_lock["version"])),
        (
            "package-lock.json packages[\"\"]",
            str_of(&package_lock["packages"][""]["version"]),
        ),
        (
            "pyproject.toml",
            after(&read("pyproject.toml"), "version = "),
        ),
        ("Makefile", after(&read("Makefile"), "VERSION := ")),
        ("CMakeLists.txt", after(&read("CMakeLists.txt"), "VERSION ")),
        ("Cargo.lock", after(entry, "version = ")),
        ("src/parser.c metadata", parser_version),
    ];
    for (file, v) in got {
        assert_eq!(v, want, "{file} disagrees with Cargo.toml");
    }
}

#[test]
fn abi_agrees() {
    let want = read("ci/tree-sitter-abi.txt");
    assert_eq!(
        parser_define(&read("src/parser.c"), "LANGUAGE_VERSION"),
        want.trim(),
        "src/parser.c vs ci/tree-sitter-abi.txt"
    );
}

#[test]
fn grammar_name_and_symbol() {
    assert_eq!(
        json("tree-sitter.json")["grammars"][0]["name"],
        "javascript"
    );
    assert!(
        read("src/parser.c").contains("TSLanguage *tree_sitter_javascript(void)"),
        "C symbol tree_sitter_javascript"
    );
}
