//! The Go tests of the publisher, the state files and the stop event (contracts_test.go,
//! storage_windows_test.go), carried over.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};

use crate::testserver::{Reply, Server};
use crate::*;

fn path(dir: &tempfile::TempDir, name: &str) -> String {
    dir.path().join(name).to_str().unwrap().to_string()
}

/// The messages a test server was sent, read out of ntfy's publish bodies.
fn sent(server: &Server) -> Vec<Message> {
    server
        .take()
        .iter()
        .map(|r| {
            let text = String::from_utf8_lossy(r);
            assert!(
                text.contains("\nauthorization: Bearer private\n"),
                "missing authentication: {text}"
            );
            let body = &text[text.find("\n\n").unwrap() + 2..];
            let v: serde_json::Value = serde_json::from_str(body).unwrap();
            decode(v["message"].as_str().unwrap().as_bytes()).unwrap()
        })
        .collect()
}

#[test]
fn publisher_sends_latest_state_before_history_after_restart() {
    let dir = tempfile::tempdir().unwrap();
    let token = path(&dir, "token");
    std::fs::write(&token, "private").unwrap();
    let unavailable = Arc::new(AtomicBool::new(true));
    let u = unavailable.clone();
    let server = Server::script(move |_, _| {
        if u.load(Ordering::SeqCst) {
            Reply::http("503 Service Unavailable", "")
        } else {
            Reply::http("200 OK", "")
        }
    });
    let now = Arc::new(AtomicI64::new(gotime::Time::now().unix_millis()));
    let clock = {
        let now = now.clone();
        Arc::new(move || gotime::Time::unix_milli(now.load(Ordering::SeqCst))) as Clock
    };
    let client = netclient::Client::new(netclient::Options {
        no_retry: true,
        ..Default::default()
    });
    let p = Publisher {
        file: path(&dir, "published.json"),
        source: "test".into(),
        url: server.url(),
        token_file: token.clone(),
        now: Some(clock.clone()),
        client: Some(client.clone()),
        ..Default::default()
    };
    let issue = Issue {
        key: "x".into(),
        title: "Down".into(),
        severity: "warning".into(),
        ..Default::default()
    };
    let cancel = Cancel::new();
    assert!(
        p.publish(&cancel, std::slice::from_ref(&issue)).is_err(),
        "outage succeeded"
    );
    now.fetch_add(60_000, Ordering::SeqCst);
    assert!(
        p.publish(&cancel, std::slice::from_ref(&issue)).is_err(),
        "outage succeeded"
    );
    unavailable.store(false, Ordering::SeqCst);
    now.fetch_add(60_000, Ordering::SeqCst);
    server.take();
    // A new publisher models process restart and recovery before delivery.
    let p = Publisher {
        file: p.file.clone(),
        source: p.source.clone(),
        url: p.url.clone(),
        token_file: token,
        now: Some(clock),
        client: Some(client),
        ..Default::default()
    };
    p.publish(&cancel, &[]).unwrap();
    let received = sent(&server);
    assert!(
        received.len() == 2
            && received[0].kind == "snapshot"
            && received[0].issues.as_deref().unwrap_or_default().is_empty()
            && received[1].kind == "resolved",
        "obsolete current state replayed: {received:?}"
    );
    let incident = received[1].incident.as_ref().unwrap();
    assert_eq!(
        incident.resolved - incident.issue.since,
        2 * 60_000,
        "occurrence time reset on repeat"
    );
    p.publish(&cancel, &[]).unwrap();
    assert_eq!(sent(&server).len(), 1, "acknowledged incident repeated");
}

#[test]
fn corrupt_durable_state_is_visible() {
    let dir = tempfile::tempdir().unwrap();
    let state = path(&dir, "state.json");
    std::fs::write(&state, "{}").unwrap();
    assert!(
        read(&state, &gotime::Time::now()).is_err(),
        "corrupt store treated as healthy"
    );
}

/// A viewer holding current.json open must not stop the listener replacing it (AHT-219):
/// with a plain read and rename the replace failed "Access is denied".
#[test]
fn atomic_replaces_a_file_a_viewer_has_open() {
    let dir = tempfile::tempdir().unwrap();
    let state = path(&dir, "current.json");
    atomic(&state, b"old").unwrap();
    let root = goos::open_root(dir.path().to_str().unwrap()).unwrap();
    // How read opens it.
    let viewer = root.open("current.json").unwrap();
    atomic(&state, b"new").expect("replace while a viewer reads");
    drop(viewer);
    assert_eq!(crate::storage::read_shared(&state).unwrap(), b"new");
}

/// No Go test: the stop event set by `request_stop` ends what `stop_requested` returned, a
/// set left from an earlier listener is cleared, and no event answers false.
#[cfg(windows)]
#[test]
fn the_stop_event_ends_the_listener() {
    let socket = format!(r"\\.\pipe\alertstate-test-{}", std::process::id());
    assert_eq!(
        request_stop(&socket),
        Ok(false),
        "no listener, yet a stop was sent"
    );
    let first = stop_requested(&socket).unwrap();
    assert_eq!(request_stop(&socket), Ok(true));
    assert_eq!(first.wait(), netclient::Ended::Canceled);
    // A second listener on the same socket starts with the old set cleared.
    let second = stop_requested(&socket).unwrap();
    std::thread::sleep(std::time::Duration::from_millis(50));
    assert!(
        second.ended().is_none(),
        "an earlier stop ended a new listener"
    );
    assert_eq!(request_stop(&socket), Ok(true));
    assert_eq!(second.wait(), netclient::Ended::Canceled);
    assert_eq!(
        stop_requested("a\0b").err().map(|e| e.0),
        Some("invalid argument".to_string())
    );
}

#[cfg(not(windows))]
#[test]
fn the_listener_is_windows_only() {
    let want = Some("the alerts listener requires Windows".to_string());
    assert_eq!(stop_requested("s").err().map(|e| e.0), want);
    assert_eq!(request_stop("s").err().map(|e| e.0), want);
}
