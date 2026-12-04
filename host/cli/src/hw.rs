//! `scribbler hw ID ...`: a printer's machine file (printers from parts) - shown, checked, and
//! changed; and its printer.cfg made to follow it (asked, backed up, through adb or offline).

use anyhow::{bail, Result};
use scribbler_core::hw;
use scribbler_core::machine::Machine;
use serde_json::{json, Value};
use std::io::{BufRead, IsTerminal, Write};

pub const USAGE: &str = "hw ID [check|json|topology|pins|templates|add TEMPLATE key=value...|remove PART|set PART key=value...|config [apply]|backups|restore-config [BACKUP]] [--config yes|no]";

fn show(v: &Value) {
    println!("{}", serde_json::to_string_pretty(v).unwrap_or_default());
}

/// key=value words as text (pins and thermistor types are text, whatever they look like).
fn words(args: &[String]) -> serde_json::Map<String, Value> {
    args.iter().filter_map(|a| a.split_once('=')).map(|(k, v)| (k.to_string(), json!(v))).collect()
}

/// What updating printer.cfg would do, in lines.
fn say_plan(p: &Value) {
    let changes: Vec<&str> = p["changes"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
    if changes.is_empty() {
        println!("printer.cfg: says what the machine file says already");
    } else {
        println!("printer.cfg would change:");
        for c in &changes {
            println!("  {c}");
        }
        for (file, lines) in p["difference"].as_object().into_iter().flatten() {
            println!("  {file}:");
            for l in lines.as_array().into_iter().flatten().filter_map(Value::as_str) {
                println!("    {l}");
            }
        }
    }
    let left: Vec<&str> = p["left"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
    if !left.is_empty() {
        println!("left as they are ({}): {}", left.len(), left.join("; "));
    }
    if let Some(w) = p["why_not"].as_str() {
        println!("it cannot be written now: {w}");
    }
}

/// Asks (on a terminal) or takes --config yes|no; then writes or says how to.
fn maybe_apply(m: &Machine, p: &Value, answer: Option<&str>) -> Result<()> {
    if p["changes"].as_array().is_none_or(Vec::is_empty) || !p["why_not"].is_null() {
        return Ok(());
    }
    let yes = match answer {
        Some("yes") => true,
        Some("no") => false,
        Some(other) => bail!("--config {other}: yes or no"),
        None if std::io::stdin().is_terminal() => {
            print!("Update printer.cfg {} (the old one is backed up beside it)? [y/N] ",
                   if p["via"] == "adb" { "in the running printer, through adb" } else { "in the printer's storage" });
            std::io::stdout().flush()?;
            let mut line = String::new();
            std::io::stdin().lock().read_line(&mut line)?;
            matches!(line.trim(), "y" | "Y" | "yes")
        }
        None => false,
    };
    if !yes {
        println!("printer.cfg not changed (`scribbler hw {} config apply` writes it)", m.id);
        return Ok(());
    }
    let plan = hw::config::plan(m, &hw::of_printer(m)?.0)?;
    let r = hw::config::apply(m, &plan)?;
    say_applied(&r);
    Ok(())
}

fn say_applied(r: &Value) {
    let written: Vec<&str> = r["written"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
    if !written.is_empty() {
        println!("written: {} ({}); backups beside them: {}", written.join(", "), r["via"].as_str().unwrap_or(""),
                 r["backups"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", "));
        println!("a copy kept in {}", r["kept_in"].as_str().unwrap_or(""));
    }
    if let Some(n) = r["note"].as_str() {
        println!("{n}");
    }
}

pub fn run(m: &mut Machine, args: &[String]) -> Result<()> {
    // --config yes|no: the answer to "update printer.cfg?", asked on a terminal otherwise
    let mut args: Vec<String> = args.to_vec();
    let mut answer = None;
    if let Some(i) = args.iter().position(|a| a == "--config") {
        answer = args.get(i + 1).cloned();
        args.drain(i..(i + 2).min(args.len()));
    }
    let (file, own) = hw::of_printer(m)?;
    match args.first().map(String::as_str) {
        None => {
            if !own {
                println!("(no machine file yet: this one is made from the printer's printer.json, not saved)");
            }
            for l in hw::show::tree(&file) {
                println!("{l}");
            }
        }
        Some("check") => {
            let issues = hw::check::check(&file);
            for i in &issues {
                println!("{:7} {}: {}", i.level, i.at, i.what);
            }
            let errors = issues.iter().filter(|i| i.level == "error").count();
            println!("{} error(s), {} warning(s){}", errors, issues.iter().filter(|i| i.level == "warning").count(),
                     if own { "" } else { " (a machine file made from printer.json, not the printer's own)" });
            if errors > 0 {
                std::process::exit(1);
            }
        }
        Some("json") => show(&file),
        Some("topology") => show(&hw::compile::topology(&file)?),
        Some("pins") => {
            for c in hw::show::pin_table(&file) {
                println!("{} ({}, on {})", c["chip"].as_str().unwrap_or(""), c["family"].as_str().unwrap_or(""), c["board"].as_str().unwrap_or(""));
                for p in c["pins"].as_array().into_iter().flatten() {
                    let on: Vec<&str> = p["parts"].as_array().into_iter().flatten().filter_map(Value::as_str).collect();
                    println!("  {:5} {:28} {}", p["pin"].as_str().unwrap_or(""), p["function"].as_str().unwrap_or(""), on.join(", "));
                }
            }
        }
        Some("templates") => {
            for t in hw::edit::TEMPLATES {
                println!("{:20} {} - {}", t.id, t.name, t.about);
                for p in t.params {
                    println!("    {}={}  {}{}", p.key, if p.default.is_empty() { "?" } else { p.default }, p.label,
                             if p.what.contains('|') { format!(" ({})", p.what.replace('|', ", ")) } else { String::new() });
                }
            }
            println!("thermistor types: {}", hw::edit::thermistor_types().join(", "));
        }
        Some(op @ ("add" | "remove" | "set")) => {
            let what = match op {
                "add" => {
                    let Some(t) = args.get(1) else { bail!("hw ID add TEMPLATE key=value ... (hw ID templates lists them)") };
                    json!({"op": "add", "template": t, "values": words(&args[2..])})
                }
                "remove" => {
                    let Some(p) = args.get(1) else { bail!("hw ID remove PART") };
                    json!({"op": "remove", "part": p})
                }
                _ => {
                    let Some(p) = args.get(1) else { bail!("hw ID set PART key=value ...") };
                    let kv = words(&args[2..]);
                    if kv.is_empty() {
                        bail!("hw ID set PART key=value ...");
                    }
                    let mut last = Value::Null;
                    for (k, v) in kv {
                        last = hw::config::change(m, &json!({"op": "set", "part": p, "key": k, "value": v}))?;
                    }
                    last
                }
            };
            let r = if what["op"].is_null() { what } else { hw::config::change(m, &what)? };
            println!("{}", r["did"].as_str().unwrap_or(""));
            for n in r["notes"].as_array().into_iter().flatten().filter_map(Value::as_str) {
                println!("note: {n}");
            }
            for i in r["issues"].as_array().into_iter().flatten() {
                println!("{}: {}: {}", i["level"].as_str().unwrap_or(""), i["at"].as_str().unwrap_or(""), i["what"].as_str().unwrap_or(""));
            }
            say_plan(&r["printer_cfg"]);
            maybe_apply(m, &r["printer_cfg"], answer.as_deref())?;
        }
        Some("config") => {
            let plan = hw::config::plan(m, &file)?;
            let p = plan.json();
            say_plan(&p);
            if args.get(1).map(String::as_str) == Some("apply") {
                if let hw::config::Via::No(why) = &plan.via {
                    bail!("{why}");
                }
                say_applied(&hw::config::apply(m, &plan)?);
            } else {
                maybe_apply(m, &p, answer.as_deref())?;
            }
        }
        Some("backups") => {
            for b in hw::config::backups(m) {
                println!("{}  {}  ({})", b["backup"].as_str().unwrap_or(""),
                         b["files"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join(", "),
                         b["changes"].as_array().into_iter().flatten().filter_map(Value::as_str).collect::<Vec<_>>().join("; "));
            }
        }
        Some("restore-config") => {
            let r = hw::config::restore(m, args.get(1).map(String::as_str))?;
            println!("backup {}", r["restored"].as_str().unwrap_or(""));
            say_applied(&r);
        }
        Some(other) => bail!("{USAGE}: not \"{other}\""),
    }
    Ok(())
}
