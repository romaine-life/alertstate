//! The producer's side (Go's publish.go): `Publisher::publish` keeps a source's current
//! conditions in its file, then sends the latest complete snapshot, then the occurrences
//! that closed. A recovered condition that could not be sent while active goes only into
//! history; it is never replayed as current.

use std::fmt;
use std::io::{self, Read};
use std::sync::Arc;

use netclient::Cancel;

use crate::model::{
    Error, Incident, Issue, KEEP_DAYS, MAX_HISTORY, MAX_MESSAGE, Message, SCHEMA, decode,
};
use crate::storage::save;

gojson::go_struct! {
    /// What a publisher keeps in its file: the revision last sent, the conditions current
    /// then, and the closed occurrences not yet sent.
    pub struct Published as "alertstate.Published" {
        pub revision: i64 = "revision" as "int64",
        pub current: Option<Vec<Issue>> = "current" as "[]alertstate.Issue",
        pub pending: Option<Vec<Incident>> = "pending" as "[]alertstate.Incident",
    }
}

/// The clock a publisher reads, Go's `Now func() time.Time`.
pub type Clock = Arc<dyn Fn() -> gotime::Time + Send + Sync>;

/// A source publishing its conditions: its state kept in `file`, sent to the ntfy server
/// at `url` with the token in `token_file`. `client` `None` is netclient's shared client and
/// `now` `None` the system's clock, as the Go's nil fields are.
#[derive(Clone, Default)]
pub struct Publisher {
    pub file: String,
    pub source: String,
    pub url: String,
    pub token_file: String,
    pub client: Option<netclient::Client>,
    pub now: Option<Clock>,
    /// See [`Message::expect_by`].
    pub expect_by: i64,
}

impl fmt::Debug for Publisher {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Publisher")
            .field("file", &self.file)
            .field("source", &self.source)
            .field("url", &self.url)
            .field("token_file", &self.token_file)
            .field("expect_by", &self.expect_by)
            .finish_non_exhaustive()
    }
}

/// The body ntfy's publish takes: Go's `map[string]any`, so its keys sorted.
#[derive(serde::Serialize)]
struct Publication<'a> {
    message: &'a str,
    priority: i64,
    title: &'a str,
    topic: &'a str,
}

fn json_error(e: gojson::Error) -> Error {
    Error(e.to_string())
}

impl Publisher {
    /// Go's `Publish`: keeps `issues` as the source's current state before sending anything,
    /// sends the latest complete snapshot, then up to 10 closed occurrences, each kept off
    /// the file once ntfy has taken it. `cancel` is the Go's context.
    pub fn publish(&self, cancel: &Cancel, issues: &[Issue]) -> Result<(), Error> {
        // The Go's lock: its folder made, then the file made and locked exclusively, so a
        // Go and a Rust publisher of one source wait for each other.
        let lock = format!("{}.lock", self.file);
        goos::mkdir_all(&gopath::dir(&lock), 0o700)?;
        let _lock = goos::lock_file(&lock)?;
        let mut old = Published::default();
        match goos::read_file(&self.file) {
            Ok(b) => {
                old = gojson::unmarshal(&b).map_err(json_error)?;
                if old.revision < 1 || old.current.is_none() {
                    return Err(Error("invalid persisted producer state".into()));
                }
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => {}
            Err(e) => return Err(e.into()),
        }
        let now = match &self.now {
            Some(now) => now(),
            None => gotime::Time::now(),
        };
        let ms = now.unix_millis();
        let old_current = old.current.as_deref().unwrap_or_default();
        let current: Vec<Issue> = issues
            .iter()
            .map(|i| {
                let mut i = i.clone().clean();
                if i.since == 0
                    && let Some(before) = old_current.iter().find(|b| b.key == i.key)
                {
                    i.since = before.since;
                }
                if i.since == 0 {
                    i.since = ms;
                }
                i
            })
            .collect();
        let mut state = Published {
            revision: ms.max(old.revision.wrapping_add(1)),
            current: Some(current.clone()),
            pending: old.pending.clone(),
        };
        for before in old_current {
            if !current
                .iter()
                .any(|i| i.key == before.key && i.since == before.since)
            {
                state.pending.get_or_insert_with(Vec::new).push(Incident {
                    source: self.source.clone(),
                    issue: before.clone(),
                    resolved: ms,
                });
            }
        }
        let cutoff = now
            .add(gotime::Duration(-KEEP_DAYS * 24 * gotime::Duration::HOUR.0))
            .unix_millis();
        if let Some(pending) = &mut state.pending {
            pending.retain(|h| h.resolved >= cutoff);
            if pending.len() > MAX_HISTORY {
                pending.drain(..pending.len() - MAX_HISTORY);
            }
        }
        let m = Message {
            schema: SCHEMA.into(),
            kind: "snapshot".into(),
            source: self.source.clone(),
            revision: state.revision,
            observed: ms,
            expect_by: self.expect_by,
            issues: Some(current),
            incident: None,
        };
        let wire = gojson::marshal(&m).map_err(json_error)?;
        decode(&wire)?;
        save(&self.file, &state)?;
        let token = goos::read_file(&self.token_file)?;
        let token = gostrings::strings::trim_space_bytes(&token);
        if token.is_empty() {
            return Err(Error("alert-state credential is missing".into()));
        }
        // A header value is text to netclient; a token byte that isn't UTF-8 goes as U+FFFD
        // where Go sends the byte (README.md, Testing).
        let token = String::from_utf8_lossy(token).into_owned();
        let client = self.client.as_ref().unwrap_or_else(|| netclient::client());
        let url = format!("{}/", self.url.trim_end_matches('/'));
        let post = |m: &Message| -> Result<(), Error> {
            let message = gojson::marshal(m).map_err(json_error)?;
            if message.len() > MAX_MESSAGE {
                return Err(Error("current alert snapshot is too large".into()));
            }
            // Go's json.Marshal writes UTF-8 only, so the text is whole.
            let message = String::from_utf8_lossy(&message);
            let body = gojson::marshal(&Publication {
                message: &message,
                priority: 1,
                title: "Current alert state",
                topic: "alert-state",
            })
            .map_err(json_error)?;
            let req = netclient::Request::new("POST", &url)
                .header("Authorization", &format!("Bearer {token}"))
                .header("Content-Type", "application/json")
                .body(body)
                .cancel_on(cancel)
                // A repeat after a lost answer is dropped by its revision (a snapshot) or its
                // incident ID (a resolved one), so it is safe to resend.
                .idempotent();
            let mut resp = client.send(req).map_err(|e| Error(e.to_string()))?;
            let read = io::copy(&mut resp.body().take(1 << 20), &mut io::sink());
            let status = resp.status();
            let status_line = resp.status_line().to_string();
            drop(resp);
            if status / 100 != 2 {
                return Err(Error(format!(
                    "alert-state delivery answered {status_line}"
                )));
            }
            read.map(|_| ()).map_err(Error::from)
        };
        post(&m)?;
        for _ in 0..10 {
            let Some(incident) = state.pending.as_deref().and_then(<[_]>::first).cloned() else {
                break;
            };
            let h = Message {
                schema: SCHEMA.into(),
                kind: "resolved".into(),
                source: self.source.clone(),
                revision: state.revision,
                observed: ms,
                expect_by: 0,
                issues: None,
                incident: Some(incident),
            };
            post(&h)?;
            if let Some(pending) = &mut state.pending {
                pending.remove(0);
            }
            save(&self.file, &state)?;
        }
        Ok(())
    }
}
