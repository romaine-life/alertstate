//! The Go package's tests of the model (contracts_test.go, expectby_test.go,
//! catalog_test.go), carried over. The publisher's and the state file's come with them.

use crate::*;

fn snapshot(rev: i64, issues: &[Issue]) -> Message {
    Message {
        schema: SCHEMA.into(),
        kind: "snapshot".into(),
        source: "test".into(),
        revision: rev,
        observed: rev,
        issues: Some(issues.to_vec()),
        ..Message::default()
    }
}

fn minutes(t: &gotime::Time, m: i64) -> gotime::Time {
    t.add(gotime::Duration(m * gotime::Duration::MINUTE.0))
}

fn len<T>(m: &Option<std::collections::BTreeMap<String, T>>) -> usize {
    m.as_ref().map_or(0, |m| m.len())
}

fn issues_of(s: &State, source: &str) -> usize {
    s.sources.as_ref().unwrap()[source]
        .issues
        .as_ref()
        .map_or(0, |i| i.len())
}

#[test]
fn current_is_authoritative_and_does_not_expire() {
    let now = gotime::Time::now();
    let mut s = new_state(&now);
    let i = Issue {
        key: "light/1".into(),
        title: "Light is down".into(),
        severity: "warning".into(),
        since: now.unix_millis(),
        ..Issue::default()
    };
    assert!(
        s.apply_batch(
            &[snapshot(now.unix_millis(), std::slice::from_ref(&i))],
            "1",
            &now
        ),
        "new issue needs attention"
    );
    s.apply_batch(
        &[snapshot(
            minutes(&now, 1).unix_millis(),
            std::slice::from_ref(&i),
        )],
        "2",
        &now,
    );
    assert_eq!(s.attention, 1, "repeat snapshot rang again");
    s.trim(&minutes(&now, 90 * 24 * 60));
    assert_eq!(issues_of(&s, "test"), 1, "active condition expired");
    s.apply_batch(&[snapshot(minutes(&now, 2).unix_millis(), &[])], "3", &now);
    assert!(
        issues_of(&s, "test") == 0 && len(&s.history) == 1 && s.attention == 1,
        "recovery must only resolve"
    );
    s.apply_batch(&[snapshot(now.unix_millis(), &[i])], "4", &now);
    assert_eq!(
        issues_of(&s, "test"),
        0,
        "old snapshot resurrected a condition"
    );
}

#[test]
fn replay_does_not_reopen_resolved_issues() {
    let now = gotime::Time::unix_milli(10);
    let mut s = new_state(&now);
    let i = Issue {
        key: "x".into(),
        title: "Down".into(),
        severity: "critical".into(),
        since: 1,
        ..Issue::default()
    };
    assert!(
        !s.apply_batch(
            &[snapshot(2, std::slice::from_ref(&i)), snapshot(3, &[])],
            "last",
            &now
        ) && s.attention == 0
            && len(&s.history) == 1,
        "backlog must be folded before attention"
    );
    s.apply_batch(&[snapshot(4, std::slice::from_ref(&i))], "4", &now);
    let h = Incident {
        source: "test".into(),
        issue: i,
        resolved: 5,
    };
    s.apply_batch(
        &[Message {
            schema: SCHEMA.into(),
            kind: "resolved".into(),
            source: "test".into(),
            revision: 5,
            observed: 5,
            incident: Some(h),
            ..Message::default()
        }],
        "5",
        &now,
    );
    assert_eq!(
        issues_of(&s, "test"),
        1,
        "history is not authority to clear current state"
    );
}

#[test]
fn incomplete_snapshot_cannot_clear_conditions() {
    for issues in ["", "null"] {
        let mut data =
            r#"{"schema":"at.alerts/v1","kind":"snapshot","source":"test","revision":1,"observed":1"#
                .to_string();
        if !issues.is_empty() {
            data += &format!(r#","issues":{issues}"#);
        }
        data += "}";
        assert!(
            decode(data.as_bytes()).is_err(),
            "missing or null set accepted"
        );
    }
    let good = gojson::marshal(&snapshot(1, &[])).unwrap();
    decode(&good).unwrap();
}

#[test]
fn missing_monitoring_never_clears_last_known_issues() {
    let now = gotime::Time::now();
    let mut s = new_state(&minutes(&now, -60));
    let c = Catalog {
        sources: Some(vec![SourceSpec {
            id: "test".into(),
            name: "Test monitor".into(),
            max_age: 60,
        }]),
    };
    s.reconcile(&c, true, 0, "", &now);
    assert_eq!(len(&s.local), 1, "stale source hidden");
    s.reconcile(&c, false, now.unix_millis(), "offline", &minutes(&now, 6));
    assert!(
        len(&s.local) == 2 && len(&s.history) == 0,
        "transport loss resolved an unknown source"
    );
    s.apply_batch(&[snapshot(minutes(&now, 7).unix_millis(), &[])], "x", &now);
    s.reconcile(&c, true, 0, "", &minutes(&now, 7));
    assert!(
        len(&s.local) == 0 && len(&s.history) == 2,
        "recovery did not resolve monitoring issues"
    );
}

#[test]
fn a_source_that_passes_its_expect_by_is_reported() {
    let now = gotime::Time::date(2026, 11, 4, 22, 0, 0, 0, gotime::Zone::Utc);
    let c = Catalog {
        sources: Some(vec![SourceSpec {
            id: "home-sync/treadmill".into(),
            name: "Home sync · treadmill".into(),
            max_age: 0,
        }]),
    };
    let mut s = new_state(&now);
    let dark = Message {
        schema: SCHEMA.into(),
        kind: "snapshot".into(),
        source: "home-sync/treadmill".into(),
        revision: 1,
        observed: now.unix_millis(),
        expect_by: minutes(&now, 20).unix_millis(),
        issues: Some(vec![]),
        incident: None,
    };
    s.apply_batch(&[dark], "1", &now);
    assert!(
        !s.reconcile(&c, true, 0, "", &minutes(&now, 19)),
        "reported before its time"
    );
    let late = minutes(&now, 21);
    assert!(
        s.reconcile(&c, true, 0, "", &late),
        "no attention for a source that did not come back"
    );
    let i = &s.local.as_ref().unwrap()["source/home-sync/treadmill"];
    assert!(i.title.contains("has not reported back"), "{:?}", s.local);
    let back = Message {
        schema: SCHEMA.into(),
        kind: "snapshot".into(),
        source: "home-sync/treadmill".into(),
        revision: 2,
        observed: late.unix_millis(),
        issues: Some(vec![]),
        ..Message::default()
    };
    s.apply_batch(&[back], "2", &late);
    s.reconcile(&c, true, 0, "", &minutes(&late, 1));
    assert_eq!(
        len(&s.local),
        0,
        "still reported after it came back: {:?}",
        s.local
    );
}

#[test]
fn a_message_without_expect_by_decodes() {
    let b = gojson::marshal(&Message {
        schema: SCHEMA.into(),
        kind: "snapshot".into(),
        source: "a".into(),
        revision: 1,
        observed: 1,
        issues: Some(vec![]),
        ..Message::default()
    })
    .unwrap();
    assert!(
        !String::from_utf8_lossy(&b).contains("expectBy"),
        "written when unset: {}",
        String::from_utf8_lossy(&b)
    );
    decode(&b).unwrap();
}

// The house's catalog is its monitors and each PC job that has reported, named for its
// PC; another source, or a malformed ID, is not a job of a PC.
#[test]
fn the_house_catalog() {
    let seen: Vec<String> = [
        "home-sync/upstairspc",
        "event-logs/nelsonpc",
        "alerts/treadmill",
        "lights/hubitat",
        "home-sync/",
        "home-sync/a/b",
        "at-update/nelsonpc",
    ]
    .map(String::from)
    .to_vec();
    let c = house_catalog(&seen);
    let h = house_sources();
    let spec = |id: &str, name: &str| SourceSpec {
        id: id.into(),
        name: name.into(),
        max_age: 0,
    };
    let want = vec![
        h[0].clone(),
        h[1].clone(),
        h[2].clone(),
        h[3].clone(),
        spec("alerts/treadmill", "Alerts · treadmill"),
        spec("event-logs/nelsonpc", "Event logs · nelsonpc"),
        spec("home-sync/upstairspc", "Home sync · upstairspc"),
    ];
    assert_eq!(c.sources.unwrap(), want);
    assert_eq!(
        house_catalog(&Vec::<String>::new()).sources.unwrap().len(),
        h.len(),
        "no state"
    );
}
