//! The state files (Go's storage.go): the listener's state read and replaced, and the
//! catalog read. A state file is read and replaced through goos's `Root`, Go's `os.Root`,
//! because on Windows it opens files shared for deleting and renames with POSIX semantics,
//! so the listener can replace `current.json` while a viewer has it open. A plain read and
//! rename can't: the listener's rename failed with "Access is denied" and stopped it
//! (AHT-219).

use std::io::{self, Write};

use gopath as filepath;

use crate::model::{
    Catalog, Error, Incident, Message, SCHEMA, State, decode, new_state, parse_catalog,
};

impl From<io::Error> for Error {
    /// A failed file call, worded as Go's `os` package words it.
    fn from(err: io::Error) -> Error {
        Error(goos::text(&err))
    }
}

fn json_error(e: gojson::Error) -> Error {
    Error(e.to_string())
}

/// Go's `Read`: the listener's state at `path`, a new one made at `now` when there is none,
/// trimmed to `now`. A file that isn't a whole state, or holds a source or an incident that
/// isn't a valid message, is an error, never an empty state.
///
/// Where several saved sources (or incidents) are invalid, the Go names whichever its map
/// gave first, which varies from run to run; this names the first by its key.
pub fn read(path: &str, now: &gotime::Time) -> Result<State, Error> {
    let b = match read_shared(path) {
        Ok(b) => b,
        Err(err) if err.kind() == io::ErrorKind::NotFound => return Ok(new_state(now)),
        Err(err) => return Err(err.into()),
    };
    let mut s: State =
        gojson::unmarshal(&b).map_err(|e| Error(format!("read current alert state: {e}")))?;
    if s.version != 1
        || s.sources.is_none()
        || s.history.is_none()
        || s.local.is_none()
        || s.cursor.is_empty()
    {
        return Err(Error("invalid current alert state file".into()));
    }
    for (source, st) in s.sources.iter().flatten() {
        let m = Message {
            schema: SCHEMA.into(),
            kind: "snapshot".into(),
            source: source.clone(),
            revision: st.revision,
            observed: st.observed,
            expect_by: 0,
            issues: st.issues.clone(),
            incident: None,
        };
        let b = gojson::marshal(&m).map_err(json_error)?;
        if let Err(e) = decode(&b) {
            return Err(Error(format!("invalid saved source {source}: {e}")));
        }
    }
    for (id, h) in s.history.iter().flatten() {
        let m = Message {
            schema: SCHEMA.into(),
            kind: "resolved".into(),
            source: h.source.clone(),
            revision: 1,
            observed: h.resolved,
            expect_by: 0,
            issues: None,
            incident: Some(Incident::clone(h)),
        };
        let b = gojson::marshal(&m).map_err(json_error)?;
        if decode(&b).is_err() || *id != h.id() {
            return Err(Error(format!("invalid saved incident {id}")));
        }
    }
    s.trim(now);
    Ok(s)
}

/// Go's `Save`: `v` as Go's `json.Marshal` writes it, replacing `path` whole.
pub fn save<T: ?Sized + serde::Serialize>(path: &str, v: &T) -> Result<(), Error> {
    let b = gojson::marshal(v).map_err(json_error)?;
    atomic(path, &b)
}

/// Go's `Atomic`: `b` written to a new file beside `path` (its folder made if missing), then
/// renamed over `path` through the folder's `Root`, so a reader sees the old file or the new
/// one, never part of one, and a reader holding it open doesn't stop the replacement.
pub fn atomic(path: &str, b: &[u8]) -> Result<(), Error> {
    let dir = filepath::dir(path);
    goos::mkdir_all(&dir, 0o700)?;
    let mut f = goos::create_temp(&dir, ".alert-state-*")?;
    let name = f.name().to_string();
    let written = f.write_all(b).and_then(|()| f.sync());
    // Closed before the rename, as the Go closes it.
    drop(f);
    let result = written
        .and_then(|()| goos::open_root(&dir))
        .and_then(|root| root.rename(&filepath::base(&name), &filepath::base(path)));
    // Go's deferred os.Remove: gone already once renamed.
    let _ = std::fs::remove_file(&name);
    result.map_err(Error::from)
}

pub(crate) fn read_shared(path: &str) -> io::Result<Vec<u8>> {
    let root = goos::open_root(&filepath::dir(path))?;
    root.read_file(&filepath::base(path))
}

/// Go's `ReadCatalog`: the catalog file at `path`, checked as [`parse_catalog`] checks it.
pub fn read_catalog(path: &str) -> Result<Catalog, Error> {
    let b = goos::read_file(path)
        .map_err(|e| Error(format!("alert source configuration: {}", goos::text(&e))))?;
    parse_catalog(&b)
}
