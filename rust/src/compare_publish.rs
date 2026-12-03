//! The publisher, the state files and the stop event side by side with the Go package
//! (ATT-91). Go's `TestComparePublish` and `TestCompareFiles` (compare_publish_test.go) run
//! generated cases and write each, with every answer the Go gave, into `$CMP_DIR`; these
//! tests run the same cases through the crate, the publisher against the same scripted
//! bytes, and print how many they compared and every difference.
//! `stop_event_crosses_languages` runs Go's half of the stop event as a child. With no
//! `CMP_DIR` they return at once, so `cargo test` passes over them. README.md, Testing, says
//! how to run them.

use std::collections::BTreeMap;
use std::sync::Arc;
use std::sync::atomic::{AtomicI64, Ordering};

use serde_json::Value;
use sha2::{Digest, Sha256};

use crate::testserver::{After, Reply, Server, replace};
use crate::*;

fn cmp_dir() -> Option<String> {
    std::env::var("CMP_DIR").ok().filter(|d| !d.is_empty())
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
        .collect()
}

/// Go's `normalize`: the case's folder, the server's address and a temporary file's random
/// number as placeholders.
fn normalize(s: &str, dir: &str, addr: &str) -> String {
    let mut s = s.to_string();
    if !dir.is_empty() {
        s = s.replace(dir, "<dir>");
    }
    if !addr.is_empty() {
        s = s.replace(addr, "<server>");
    }
    const TEMP: &str = ".alert-state-";
    let mut out = String::new();
    let mut rest = s.as_str();
    while let Some(i) = rest.find(TEMP) {
        out.push_str(&rest[..i + TEMP.len()]);
        rest = &rest[i + TEMP.len()..];
        let digits = rest.bytes().take_while(u8::is_ascii_digit).count();
        if digits > 0 {
            out.push('N');
            rest = &rest[digits..];
        }
    }
    out + rest
}

/// The differences that are netclient's wording, not this crate's: netclient words these
/// failures as hyper and the url crate do where Go's `net/http` has its own words (left as
/// they are, ATT-52). Each is named in README.md, Testing.
fn known(go: &str, rust: &str) -> Option<&'static str> {
    let same_start = |g: &str, r: &str| {
        go.strip_suffix(g)
            .zip(rust.strip_suffix(r))
            .is_some_and(|(a, b)| a == b)
    };
    if same_start(
        "net/http: HTTP/1.x transport connection broken: unexpected EOF",
        "EOF",
    ) {
        return Some("netclient words a connection closed after a 1xx answer as EOF");
    }
    if go.contains("net/http: HTTP/1.x transport connection broken: malformed HTTP response")
        && rust.contains("net/http: malformed HTTP response: ")
    {
        return Some("netclient words a malformed status line as hyper does");
    }
    if go.ends_with(": missing protocol scheme") && rust.ends_with(": relative URL without a base")
    {
        return Some("netclient words a URL with no scheme as the url crate does");
    }
    if go.ends_with("invalid byte in chunk length") && rust.contains("Invalid chunk size line") {
        return Some("netclient words a malformed chunk as hyper does");
    }
    None
}

/// The difference in what was sent: a token byte that isn't UTF-8 goes as U+FFFD, since
/// netclient takes a header value as text, where Go sends the byte. The requests read the
/// same once each is read as UTF-8 with such bytes replaced.
fn known_requests(go: &[String], rust: &[String]) -> Option<&'static str> {
    let lossy = |r: &String| String::from_utf8_lossy(&unhex(r)).into_owned();
    (go.len() == rust.len() && go.iter().map(lossy).eq(rust.iter().map(lossy))).then_some(
        "a token byte that isn't UTF-8 is sent as U+FFFD: netclient takes header values as text",
    )
}

fn recorded(path: &std::path::Path) -> String {
    match std::fs::read(path) {
        Err(_) => "-".to_string(),
        Ok(b) if b.len() > 64 * 1024 => format!("sha256:{}", hex(&Sha256::digest(&b))),
        Ok(b) => hex(&b),
    }
}

fn reply(v: &Value) -> Reply {
    Reply {
        raw: unhex(v["raw"].as_str().unwrap()),
        after: match v["after"].as_str().unwrap() {
            "hang" => After::Hang,
            "keep" => After::Keep,
            _ => After::Close,
        },
    }
}

fn set_up(path: &std::path::Path, f: &Value) {
    match f["kind"].as_str() {
        Some("dir") => std::fs::create_dir(path).unwrap(),
        Some("file") => std::fs::write(path, unhex(f["text"].as_str().unwrap_or(""))).unwrap(),
        _ => {}
    }
}

fn strings(v: &Value) -> Vec<String> {
    v.as_array()
        .map(|a| a.iter().map(|s| s.as_str().unwrap().to_string()).collect())
        .unwrap_or_default()
}

/// Shows a recorded hex text as text, for a difference.
fn shown(s: &str) -> String {
    if s == "-" || s.starts_with("sha256:") {
        return s.to_string();
    }
    String::from_utf8_lossy(&unhex(s)).into_owned()
}

fn print_counts(
    what: &str,
    cases: usize,
    steps: usize,
    differences: usize,
    known: &BTreeMap<&str, usize>,
) {
    println!("{what}: {cases} cases, {steps} steps, {differences} differences");
    for (why, n) in known {
        println!("  known, {n} steps: {why}");
    }
}

#[test]
fn publisher_answers_are_gos() {
    let Some(dir) = cmp_dir() else { return };
    let cases: Vec<Value> =
        serde_json::from_slice(&std::fs::read(format!("{dir}/go-publish.json")).unwrap()).unwrap();
    let (mut steps, mut differences) = (0, 0);
    let mut known_counts = BTreeMap::<&str, usize>::new();
    for case in &cases {
        let name = case["name"].as_str().unwrap();
        let root = tempfile::tempdir().unwrap();
        let root_s = root.path().to_str().unwrap().to_string();
        let state = root.path().join("state");
        if !case["no_dir"].as_bool().unwrap_or(false) {
            std::fs::create_dir(&state).unwrap();
            set_up(&state.join("published.json"), &case["file"]);
            if case["lock_dir"].as_bool().unwrap_or(false) {
                std::fs::create_dir(state.join("published.json.lock")).unwrap();
            }
        }
        let token = root.path().join("token");
        set_up(&token, &case["token"]);
        let replies = case["replies"]
            .as_array()
            .map(|a| a.iter().map(reply).collect())
            .unwrap_or_default();
        let server = Server::replies(replies);
        let addr = server.addr().to_string();
        let now = Arc::new(AtomicI64::new(0));
        let clock = {
            let now = now.clone();
            Arc::new(move || gotime::Time::unix_milli(now.load(Ordering::SeqCst))) as Clock
        };
        let p = Publisher {
            file: state.join("published.json").to_str().unwrap().to_string(),
            source: case["source"].as_str().unwrap().to_string(),
            url: match case["url"].as_str().unwrap() {
                "server" => server.url(),
                "server//" => format!("{}//", server.url()),
                "unreachable" => "http://127.0.0.1:1".to_string(),
                _ => "://x".to_string(),
            },
            token_file: token.to_str().unwrap().to_string(),
            client: Some(netclient::Client::new(netclient::Options {
                no_retry: true,
                ..Default::default()
            })),
            now: Some(clock),
            expect_by: case["expectBy"].as_i64().unwrap_or(0),
        };
        for (i, (st, want)) in case["steps"]
            .as_array()
            .unwrap()
            .iter()
            .zip(case["results"].as_array().unwrap())
            .enumerate()
        {
            now.store(st["now"].as_i64().unwrap(), Ordering::SeqCst);
            let issues: Vec<Issue> = if st["issues"].is_null() {
                Vec::new()
            } else {
                gojson::unmarshal(st["issues"].to_string().as_bytes()).unwrap()
            };
            let cancel = Cancel::new();
            if st["canceled"].as_bool().unwrap_or(false) {
                cancel.cancel();
            }
            let got = p.publish(&cancel, &issues);
            let err = got
                .err()
                .map(|e| normalize(&e.to_string(), &root_s, &addr))
                .unwrap_or_default();
            let file = recorded(&state.join("published.json"));
            let requests: Vec<String> = server
                .take()
                .iter()
                .map(|r| hex(&replace(r, addr.as_bytes(), b"<server>")))
                .collect();
            steps += 1;
            let mut diff = Vec::new();
            let want_err = want["err"].as_str().unwrap_or("");
            if let Some(why) = known(want_err, &err) {
                *known_counts.entry(why).or_default() += 1;
            } else if err != want_err {
                diff.push(format!("  err go:   {want_err:?}\n  err rust: {err:?}"));
            }
            if file != want["file"].as_str().unwrap() {
                diff.push(format!(
                    "  file go:   {:?}\n  file rust: {:?}",
                    shown(want["file"].as_str().unwrap()),
                    shown(&file)
                ));
            }
            let want_requests = strings(&want["requests"]);
            if requests != want_requests {
                if let Some(why) = known_requests(&want_requests, &requests) {
                    *known_counts.entry(why).or_default() += 1;
                } else {
                    diff.push(format!(
                        "  requests go:   {:?}\n  requests rust: {:?}",
                        want_requests.iter().map(|r| shown(r)).collect::<Vec<_>>(),
                        requests.iter().map(|r| shown(r)).collect::<Vec<_>>()
                    ));
                }
            }
            if !diff.is_empty() {
                differences += 1;
                println!("DIFF {name} step {i}\n{}", diff.join("\n"));
            }
        }
    }
    print_counts("publisher", cases.len(), steps, differences, &known_counts);
    assert_eq!(differences, 0);
}

#[test]
fn file_answers_are_gos() {
    let Some(dir) = cmp_dir() else { return };
    let cases: Vec<Value> =
        serde_json::from_slice(&std::fs::read(format!("{dir}/go-files.json")).unwrap()).unwrap();
    let mut counts = BTreeMap::<String, (usize, usize)>::new();
    for case in &cases {
        let op = case["op"].as_str().unwrap();
        let root = tempfile::tempdir().unwrap();
        let root_s = root.path().to_str().unwrap().to_string();
        let state = root.path().join("state");
        let where_ = case["where"].as_str().unwrap_or("");
        match where_ {
            "no_dir" => {}
            "file_dir" => std::fs::write(&state, "x").unwrap(),
            _ => std::fs::create_dir(&state).unwrap(),
        }
        let path = state.join("current.json");
        if where_.is_empty() {
            set_up(&path, &case["file"]);
        }
        let path = path.to_str().unwrap();
        let answer = |b: Vec<u8>| {
            if b.len() > 64 * 1024 {
                format!("sha256:{}", hex(&Sha256::digest(&b)))
            } else {
                String::from_utf8(b).unwrap()
            }
        };
        let got = if op == "read" {
            let now = gotime::Time::unix_milli(case["now"].as_i64().unwrap());
            read(path, &now).map(|s| answer(gojson::marshal(&s).unwrap()))
        } else {
            read_catalog(path).map(|c| answer(gojson::marshal(&c).unwrap()))
        };
        let got = got.unwrap_or_else(|e| format!("error: {}", normalize(&e.0, &root_s, "")));
        let want = case["out"].as_str().unwrap();
        let n = counts.entry(op.to_string()).or_default();
        n.0 += 1;
        if got != want {
            n.1 += 1;
            println!(
                "DIFF {op} {} {:?}\n  go:   {want:?}\n  rust: {got:?}",
                case["name"].as_str().unwrap(),
                shown(case["file"]["text"].as_str().unwrap_or(""))
                    .chars()
                    .take(300)
                    .collect::<String>()
            );
        }
    }
    let mut total = (0, 0);
    for (op, (n, d)) in &counts {
        println!("{op}: {n} cases, {d} differences");
        total = (total.0 + n, total.1 + d);
    }
    assert_eq!(total.1, 0);
}

/// Runs Go's `TestStopPeer` with `peer` as its job, giving its output's lines as they come.
#[cfg(windows)]
fn go_peer(peer: &str) -> (std::process::Child, std::sync::mpsc::Receiver<String>) {
    use std::io::BufRead;
    let repo = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap();
    let mut child = std::process::Command::new("go")
        .args(["test", "-count=1", "-v", "-run", "^TestStopPeer$", "."])
        .current_dir(repo)
        .env("CMP_STOP_PEER", peer)
        .stdout(std::process::Stdio::piped())
        .spawn()
        .unwrap();
    let out = child.stdout.take().unwrap();
    let (tx, rx) = std::sync::mpsc::channel();
    std::thread::spawn(move || {
        for line in std::io::BufReader::new(out).lines().map_while(Result::ok) {
            let _ = tx.send(line);
        }
    });
    (child, rx)
}

#[cfg(windows)]
fn expect(rx: &std::sync::mpsc::Receiver<String>, want: &str) {
    let deadline = std::time::Instant::now() + std::time::Duration::from_secs(120);
    loop {
        let left = deadline.saturating_duration_since(std::time::Instant::now());
        match rx.recv_timeout(left) {
            Ok(line) if line == want => return,
            Ok(line) => assert!(
                !line.starts_with("error:")
                    && !line.starts_with("answer:")
                    && line != "not stopped",
                "Go said {line:?}, waiting for {want:?}"
            ),
            Err(e) => panic!("Go never said {want:?}: {e}"),
        }
    }
}

/// A Go listener stops for the crate's `request_stop`, and the crate's listener for Go's
/// `RequestStop`; with no listener each answers false.
#[cfg(windows)]
#[test]
fn stop_event_crosses_languages() {
    if cmp_dir().is_none() {
        return;
    }
    let socket = format!(r"\\.\pipe\alertstate-cmp-{}", std::process::id());
    let (mut go, rx) = go_peer(&format!("request:{socket}"));
    expect(&rx, "answer: false <nil>");
    go.wait().unwrap();

    let (mut go, rx) = go_peer(&format!("listen:{socket}"));
    expect(&rx, "ready");
    assert_eq!(request_stop(&socket), Ok(true));
    expect(&rx, "stopped");
    go.wait().unwrap();
    println!("stop event: a Go listener stopped by the crate");

    let listener = stop_requested(&socket).unwrap();
    let (mut go, rx) = go_peer(&format!("request:{socket}"));
    expect(&rx, "answer: true <nil>");
    go.wait().unwrap();
    assert_eq!(listener.wait(), netclient::Ended::Canceled);
    println!("stop event: the crate's listener stopped by Go");
}
