//! The crate side by side with the Go package (ATT-91). Go's `TestCompare` (compare_test.go)
//! writes generated inputs and the Go's answers into `$CMP_DIR/go-model.json`; this test
//! runs the same inputs through the crate and prints how many it compared and every
//! difference. With no `CMP_DIR` it returns at once, so `cargo test` passes over it.
//! README.md, Testing, says how to run it.

use serde_json::Value;
use sha2::{Digest, Sha256};

use crate::*;

fn state_text(s: &State) -> String {
    let b = gojson::marshal(s).unwrap();
    if b.len() > 64 * 1024 {
        let h = Sha256::digest(&b);
        return format!(
            "sha256:{}",
            h.iter().map(|x| format!("{x:02x}")).collect::<String>()
        );
    }
    String::from_utf8(b).unwrap()
}

fn answer<T: serde::Serialize>(r: Result<T, Error>) -> String {
    match r {
        Ok(v) => String::from_utf8(gojson::marshal(&v).unwrap()).unwrap(),
        Err(e) => format!("error: {e}"),
    }
}

fn from<T: gojson::Decode + Default + Send>(v: &Value) -> T {
    gojson::unmarshal(v.to_string().as_bytes()).unwrap()
}

#[test]
fn every_answer_is_gos() {
    let Some(dir) = std::env::var("CMP_DIR").ok().filter(|d| !d.is_empty()) else {
        return;
    };
    let all: Value =
        serde_json::from_slice(&std::fs::read(format!("{dir}/go-model.json")).unwrap()).unwrap();
    let mut counts = std::collections::BTreeMap::<String, (usize, usize)>::new();
    let mut tally = |op: &str, same: bool| {
        let n = counts.entry(op.to_string()).or_default();
        n.0 += 1;
        if !same {
            n.1 += 1;
        }
    };
    for (n, seq) in all["sequences"].as_array().unwrap().iter().enumerate() {
        let created = gotime::Time::unix_milli(seq["created"].as_i64().unwrap());
        let mut s = new_state(&created);
        for (k, st) in seq["steps"].as_array().unwrap().iter().enumerate() {
            let now = gotime::Time::unix_milli(st["now"].as_i64().unwrap());
            let op = st["op"].as_str().unwrap();
            let changed = if op == "apply" {
                let messages: Vec<Message> = st["messages"]
                    .as_array()
                    .map(|a| a.iter().map(from).collect())
                    .unwrap_or_default();
                s.apply_batch(&messages, st["cursor"].as_str().unwrap_or(""), &now)
            } else {
                s.problems = st.get("problems").filter(|p| !p.is_null()).map(from);
                let c: Catalog = from(&st["catalog"]);
                s.reconcile(
                    &c,
                    st["connected"].as_bool().unwrap_or(false),
                    st["downSince"].as_i64().unwrap_or(0),
                    st["detail"].as_str().unwrap_or(""),
                    &now,
                )
            };
            let state = state_text(&s);
            let same = changed == st["changed"].as_bool().unwrap()
                && state == st["state"].as_str().unwrap();
            tally(op, same);
            if !same {
                println!(
                    "DIFF sequence {n} step {k} ({op})\n  go:   {} {}\n  rust: {changed} {state}",
                    st["changed"], st["state"]
                );
            }
        }
    }
    for c in all["singles"].as_array().unwrap() {
        let (op, input) = (c["op"].as_str().unwrap(), c["in"].as_str().unwrap());
        let got = match op {
            "decode" => answer(decode(input.as_bytes())),
            "house_catalog" => {
                // Go's are a map's keys: each once.
                let ids: Option<std::collections::BTreeSet<String>> =
                    serde_json::from_str(input).unwrap();
                answer(Ok(house_catalog(ids.iter().flatten())))
            }
            "parse_catalog" => answer(parse_catalog(input.as_bytes())),
            "text" => text(input),
            "listener_lock" => listener_lock(input),
            "listener_stop" => listener_stop(input),
            _ => panic!("unknown op {op}"),
        };
        let want = c["out"].as_str().unwrap();
        tally(op, got == want);
        if got != want {
            println!(
                "DIFF {op} {:?}\n  go:   {want:?}\n  rust: {got:?}",
                input.chars().take(300).collect::<String>()
            );
        }
    }
    let mut total = (0, 0);
    for (op, (n, d)) in &counts {
        println!("{op}: {n} cases, {d} differences");
        total = (total.0 + n, total.1 + d);
    }
    println!("all: {} cases, {} differences", total.0, total.1);
    assert_eq!(total.1, 0);
}
