//! The one form of the repository's JSON data files (the parts library, host/core/parts/) and of
//! the machine files `scribbler hw` writes (hardware.json): two spaces of indentation, the keys
//! in the order they have, an array of plain values (strings, numbers, true, false, null) on one
//! line where that line stays within `WIDTH`, everything else one item per line, and a newline
//! at the end. Reading a machine file (written by hand too) takes `//` comments.
//!
//! A test holds the parts library to this form; `SCRIBBLER_FMT_JSON=write cargo test -p
//! scribbler-core json_files` rewrites the files that are not (their values unchanged).

use serde_json::Value;

/// The longest line on which an array of plain values stays whole.
pub const WIDTH: usize = 120;

/// `v` in the form, with its newline.
pub fn to_string(v: &Value) -> String {
    let mut out = String::new();
    write(v, 0, 0, &mut out);
    out.push('\n');
    out
}

fn plain(v: &Value) -> String {
    serde_json::to_string(v).unwrap_or_default()
}

/// `v` at the indentation `level`, starting at column `col` of its line.
fn write(v: &Value, level: usize, col: usize, out: &mut String) {
    let inner = "  ".repeat(level + 1);
    match v {
        Value::Array(a) if !a.is_empty() => {
            if a.iter().all(|x| !x.is_array() && !x.is_object()) {
                let line = format!("[{}]", a.iter().map(plain).collect::<Vec<_>>().join(", "));
                // (and the comma after it)
                if col + line.chars().count() < WIDTH {
                    out.push_str(&line);
                    return;
                }
            }
            out.push_str("[\n");
            for (i, x) in a.iter().enumerate() {
                out.push_str(&inner);
                write(x, level + 1, inner.len(), out);
                out.push_str(if i + 1 < a.len() { ",\n" } else { "\n" });
            }
            out.push_str(&"  ".repeat(level));
            out.push(']');
        }
        Value::Object(o) if !o.is_empty() => {
            out.push_str("{\n");
            for (i, (k, x)) in o.iter().enumerate() {
                let key = plain(&Value::String(k.clone()));
                out.push_str(&inner);
                out.push_str(&key);
                out.push_str(": ");
                write(x, level + 1, inner.len() + key.chars().count() + 2, out);
                out.push_str(if i + 1 < o.len() { ",\n" } else { "\n" });
            }
            out.push_str(&"  ".repeat(level));
            out.push('}');
        }
        _ => out.push_str(&plain(v)),
    }
}

/// JSON that may have `//` comments (to the end of their line, outside strings).
pub fn from_str(text: &str) -> serde_json::Result<Value> {
    serde_json::from_str(&without_comments(text))
}

/// `text` with its `//` comments blanked out (the lines kept, so that an error's line is the file's).
fn without_comments(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let (mut in_string, mut escaped) = (false, false);
    let mut chars = text.chars().peekable();
    while let Some(c) = chars.next() {
        if in_string {
            (in_string, escaped) = (escaped || c != '"', !escaped && c == '\\');
        } else if c == '"' {
            in_string = true;
        } else if c == '/' && chars.peek() == Some(&'/') {
            while chars.peek().is_some_and(|&n| n != '\n') {
                chars.next();
            }
            continue;
        }
        out.push(c);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::path::{Path, PathBuf};

    #[test]
    fn the_form() {
        let v = json!({"schema": "device", "kinds": ["probe", "eddy"], "none": [], "empty": {}, "n": 1.5,
                       "pins": [{"pin": "PA0", "level": null}], "nested": [[1, 2], [3]],
                       "long": ["a".repeat(60), "b".repeat(60)]});
        let text = to_string(&v);
        assert_eq!(text, format!("{{\n  \"schema\": \"device\",\n  \"kinds\": [\"probe\", \"eddy\"],\n  \"none\": [],\n  \"empty\": {{}},\n  \"n\": 1.5,\n  \
            \"pins\": [\n    {{\n      \"pin\": \"PA0\",\n      \"level\": null\n    }}\n  ],\n  \"nested\": [\n    [1, 2],\n    [3]\n  ],\n  \
            \"long\": [\n    \"{}\",\n    \"{}\"\n  ]\n}}\n", "a".repeat(60), "b".repeat(60)));
        assert_eq!(serde_json::from_str::<Value>(&text).unwrap(), v);
    }

    #[test]
    fn comments_are_read_past() {
        let text = "{\n  // a printer's machine file, by hand\n  \"url\": \"http://x//y\", // not a comment inside a string\n  \
                    \"quote\": \"a \\\" // b\",\n  \"n\": 1 // the end\n}\n";
        assert_eq!(from_str(text).unwrap(), json!({"url": "http://x//y", "quote": "a \" // b", "n": 1}));
        // an error's line is the file's
        let e = from_str("{\n // one\n // two\n \"a\": ,\n}").unwrap_err();
        assert_eq!(e.line(), 4);
    }

    fn json_files(dir: &Path, out: &mut Vec<PathBuf>) {
        for e in std::fs::read_dir(dir).unwrap().flatten() {
            let p = e.path();
            if p.is_dir() {
                json_files(&p, out);
            } else if p.extension().is_some_and(|x| x == "json") {
                out.push(p);
            }
        }
    }

    /// Every file of the parts library in the form (`to_string`). Not held to it: the files laid out
    /// by hand one record to a line (src/models.json, boards.json, attachments.json, mods.json,
    /// tweaks.json, recipes/), which the form would spread over several times their lines, and
    /// src/testdata/hw (descriptions as serde_json writes printer.json: hw/tests.rs holds them to that).
    #[test]
    fn json_files_are_in_their_form() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"));
        let mut files = Vec::new();
        json_files(&root.join("parts"), &mut files);
        files.sort();
        assert!(files.len() > 50, "the parts library is not where it was: {}", root.join("parts").display());
        let rewrite = std::env::var("SCRIBBLER_FMT_JSON").is_ok_and(|v| v == "write");
        let mut wrong = Vec::new();
        for f in files {
            let text = std::fs::read_to_string(&f).unwrap().replace("\r\n", "\n");
            let v: Value = serde_json::from_str(&text).unwrap_or_else(|e| panic!("{}: {e}", f.display()));
            let form = to_string(&v);
            if text != form {
                if rewrite {
                    std::fs::write(&f, &form).unwrap();
                } else {
                    wrong.push(f.strip_prefix(root).unwrap_or(&f).display().to_string());
                }
            }
        }
        assert!(wrong.is_empty(), "not in the form of the repository's JSON files (jsonfmt.rs): {}\n\
            Rewrite them (values unchanged): SCRIBBLER_FMT_JSON=write cargo test -p scribbler-core json_files", wrong.join(", "));
    }
}
