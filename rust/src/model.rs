//! Current conditions, kept apart from notification history (Go's model.go, catalog.go and
//! listener.go's names): the `at.alerts/v1` messages, their checks, and the state the
//! alerts listener folds them into.

use std::collections::{BTreeMap, BTreeSet};
use std::fmt;

use sha2::{Digest, Sha256};

pub const SCHEMA: &str = "at.alerts/v1";
pub const MAX_HISTORY: usize = 10000;
pub const KEEP_DAYS: i64 = 30;
pub const MAX_MESSAGE: usize = 256 * 1024;

fn is_empty(s: &str) -> bool {
    s.is_empty()
}

fn is_zero(n: &i64) -> bool {
    *n == 0
}

fn no_problems(p: &Option<BTreeMap<String, String>>) -> bool {
    p.as_ref().is_none_or(BTreeMap::is_empty)
}

gojson::go_struct! {
    /// One condition. `since`, in Unix milliseconds, identifies an occurrence of it.
    pub struct Issue as "alertstate.Issue" {
        pub key: String = "key" as "string",
        pub title: String = "title" as "string",
        #[serde(skip_serializing_if = "is_empty")]
        pub detail: String = "detail" as "string",
        pub severity: String = "severity" as "string",
        pub since: i64 = "since" as "int64",
        #[serde(skip_serializing_if = "is_empty")]
        pub url: String = "url" as "string",
    }
}

gojson::go_struct! {
    /// A closed occurrence of a condition.
    pub struct Incident as "alertstate.Incident" {
        pub source: String = "source" as "string",
        pub issue: Issue = "issue" as "alertstate.Issue",
        pub resolved: i64 = "resolved" as "int64",
    }
}

impl Incident {
    pub fn id(&self) -> String {
        id(&self.source, &self.issue)
    }
}

/// An occurrence's ID: the first half of the SHA-256 of its source, key and start.
pub fn id(source: &str, i: &Issue) -> String {
    let h = Sha256::digest(format!("{source}\n{}\n{}", i.key, i.since));
    h[..16].iter().map(|b| format!("{b:02x}")).collect()
}

gojson::go_struct! {
    /// One message on the alert-state topic: a complete snapshot of a source's current
    /// conditions, or one resolved incident.
    pub struct Message as "alertstate.Message" {
        pub schema: String = "schema" as "string",
        pub kind: String = "kind" as "string",
        pub source: String = "source" as "string",
        pub revision: i64 = "revision" as "int64",
        pub observed: i64 = "observed" as "int64",
        /// When, in Unix milliseconds, a job source going dark says to hear from it again.
        /// Passing it with no newer snapshot is a monitoring issue.
        #[serde(skip_serializing_if = "is_zero")]
        pub expect_by: i64 = "expectBy" as "int64",
        pub issues: Option<Vec<Issue>> = "issues" as "[]alertstate.Issue",
        #[serde(skip_serializing_if = "Option::is_none")]
        pub incident: Option<Incident> = "incident" as "*alertstate.Incident",
    }
}

gojson::go_struct! {
    /// A source the listener expects. A zero `max_age` is a job's result, not an always-on
    /// monitor.
    pub struct SourceSpec as "alertstate.SourceSpec" {
        pub id: String = "id" as "string",
        pub name: String = "name" as "string",
        pub max_age: i64 = "max_age_seconds" as "int64",
    }
}

gojson::go_struct! {
    pub struct Catalog as "alertstate.Catalog" {
        pub sources: Option<Vec<SourceSpec>> = "sources" as "[]alertstate.SourceSpec",
    }
}

gojson::go_struct! {
    /// A source's last snapshot.
    pub struct Source as "alertstate.Source" {
        pub revision: i64 = "revision" as "int64",
        pub observed: i64 = "observed" as "int64",
        #[serde(skip_serializing_if = "is_zero")]
        pub expect_by: i64 = "expectBy" as "int64",
        pub issues: Option<Vec<Issue>> = "issues" as "[]alertstate.Issue",
    }
}

gojson::go_struct! {
    /// The listener's state: each source's current conditions, closed occurrences, the
    /// listener's own monitoring conditions, and how often attention was called.
    pub struct State as "alertstate.State" {
        pub version: i64 = "version" as "int",
        pub created: i64 = "created" as "int64",
        pub cursor: String = "cursor" as "string",
        pub sources: Option<BTreeMap<String, Source>> = "sources" as "map[string]alertstate.Source",
        pub history: Option<BTreeMap<String, Incident>> = "history" as "map[string]alertstate.Incident",
        pub local: Option<BTreeMap<String, Issue>> = "local" as "map[string]alertstate.Issue",
        #[serde(skip_serializing_if = "no_problems")]
        pub problems: Option<BTreeMap<String, String>> = "problems" as "map[string]string",
        pub attention: u64 = "attention" as "uint64",
    }
}

/// Why a message was refused, worded as the Go's error.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Error(pub String);

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for Error {}

/// Go's `New`: an empty state made at `now`.
pub fn new_state(now: &gotime::Time) -> State {
    State {
        version: 1,
        created: now.unix_millis(),
        cursor: "all".into(),
        sources: Some(BTreeMap::new()),
        history: Some(BTreeMap::new()),
        local: Some(BTreeMap::new()),
        problems: None,
        attention: 0,
    }
}

/// Go's `Text`: control characters become spaces, and runs of white space one space, none
/// at the ends.
pub fn text(s: &str) -> String {
    let mapped: String = s
        .chars()
        .map(|c| if c.is_control() { ' ' } else { c })
        .collect();
    gostrings::strings::fields(&mapped).join(" ")
}

/// Go's `Rank`: critical above everything else.
pub fn rank(s: &str) -> i32 {
    if s == "critical" { 2 } else { 1 }
}

impl Issue {
    pub(crate) fn clean(mut self) -> Issue {
        self.key = text(&self.key);
        self.title = text(&self.title);
        self.detail = text(&self.detail);
        self.url = text(&self.url);
        if self.severity.is_empty() {
            self.severity = "warning".into();
        }
        self
    }
}

fn fail<T>(text: impl Into<String>) -> Result<T, Error> {
    Err(Error(text.into()))
}

/// Go's `Decode`: reads a message, refusing one that isn't a valid `at.alerts/v1` message,
/// and cleans its conditions' text.
pub fn decode(b: &[u8]) -> Result<Message, Error> {
    if b.len() > MAX_MESSAGE {
        return fail(format!("alert state exceeds {MAX_MESSAGE} bytes"));
    }
    let mut m: Message = gojson::unmarshal(b).map_err(|e| Error(e.to_string()))?;
    if m.schema != SCHEMA
        || text(&m.source) != m.source
        || m.source.is_empty()
        || m.source.len() > 150
        || m.revision < 1
        || m.observed < 1
    {
        return fail("alert source sent an invalid state envelope");
    }
    let valid = |i: &Issue| {
        !i.key.is_empty()
            && !i.title.is_empty()
            && i.since > 0
            && (i.severity == "warning" || i.severity == "critical")
    };
    match m.kind.as_str() {
        "snapshot" => {
            let Some(issues) = &mut m.issues else {
                return fail("a complete snapshot requires an explicit issues array");
            };
            if issues.len() > 1024 {
                return fail("too many current conditions");
            }
            let mut keys = BTreeSet::new();
            for i in issues.iter_mut() {
                let c = std::mem::take(i).clean();
                if !valid(&c) || keys.contains(&c.key) {
                    return fail("invalid or duplicate condition key");
                }
                keys.insert(c.key.clone());
                *i = c;
            }
        }
        "resolved" => {
            let source = m.source.clone();
            let Some(incident) = m.incident.as_mut().filter(|i| i.source == source) else {
                return fail("invalid resolved incident");
            };
            incident.issue = std::mem::take(&mut incident.issue).clean();
            if !valid(&incident.issue) || incident.resolved < incident.issue.since {
                return fail("invalid incident times");
            }
        }
        kind => {
            return fail(format!(
                "unknown alert state kind {}",
                gostrings::strconv::quote(kind)
            ));
        }
    }
    Ok(m)
}

impl State {
    fn sources_mut(&mut self) -> &mut BTreeMap<String, Source> {
        self.sources.get_or_insert_with(BTreeMap::new)
    }
    fn history_mut(&mut self) -> &mut BTreeMap<String, Incident> {
        self.history.get_or_insert_with(BTreeMap::new)
    }

    fn apply(&mut self, m: &Message, now: &gotime::Time) {
        if m.kind == "resolved" {
            if let Some(incident) = &m.incident {
                self.history_mut().insert(incident.id(), incident.clone());
            }
            return;
        }
        let previous = self
            .sources
            .as_ref()
            .and_then(|s| s.get(&m.source))
            .cloned()
            .unwrap_or_default();
        if previous.revision >= m.revision {
            return;
        }
        let issues = m.issues.as_deref().unwrap_or_default();
        let next: BTreeSet<String> = issues.iter().map(|i| id(&m.source, i)).collect();
        for i in previous.issues.as_deref().unwrap_or_default() {
            if !next.contains(&id(&m.source, i)) {
                let h = Incident {
                    source: m.source.clone(),
                    issue: i.clone(),
                    resolved: m.observed,
                };
                self.history_mut().entry(h.id()).or_insert(h);
            }
        }
        self.sources_mut().insert(
            m.source.clone(),
            Source {
                revision: m.revision,
                observed: m.observed,
                expect_by: m.expect_by,
                issues: m.issues.clone(),
            },
        );
        self.trim(now);
    }

    fn active_map(&self) -> BTreeMap<String, Issue> {
        let mut out = BTreeMap::new();
        for (source, st) in self.sources.iter().flatten() {
            for i in st.issues.as_deref().unwrap_or_default() {
                out.insert(id(source, i), i.clone());
            }
        }
        for (key, i) in self.local.iter().flatten() {
            out.insert(format!("local/{key}"), i.clone());
        }
        out
    }

    /// Go's `ApplyBatch`: catches up completely before deciding attention, so an old
    /// failure followed by its recovery in the replay never reopens the alerts window.
    pub fn apply_batch(&mut self, messages: &[Message], cursor: &str, now: &gotime::Time) -> bool {
        let before = self.active_map();
        for m in messages {
            self.apply(m, now);
        }
        if !cursor.is_empty() {
            self.cursor = cursor.to_string();
        }
        let mut changed = false;
        for (id, i) in self.active_map() {
            match before.get(&id) {
                Some(old) if rank(&i.severity) <= rank(&old.severity) => {}
                _ => {
                    self.attention = self.attention.wrapping_add(1);
                    changed = true;
                }
            }
        }
        self.trim(now);
        changed
    }

    /// Go's `Reconcile`: the listener's own monitoring conditions, from whether alerts are
    /// arriving, which sources are late, and which data needs attention.
    pub fn reconcile(
        &mut self,
        c: &Catalog,
        connected: bool,
        down_since: i64,
        detail: &str,
        now: &gotime::Time,
    ) -> bool {
        let mut next = BTreeMap::<String, Issue>::new();
        let ms = now.unix_millis();
        if !connected && down_since > 0 && ms.wrapping_sub(down_since) >= 5 * 60 * 1000 {
            next.insert(
                "connection".into(),
                Issue {
                    key: "connection".into(),
                    title: "Alerts are not arriving on this PC".into(),
                    detail: text(detail),
                    severity: "critical".into(),
                    since: down_since,
                    url: String::new(),
                },
            );
        }
        if connected {
            for spec in c.sources.iter().flatten() {
                let st = self
                    .sources
                    .as_ref()
                    .and_then(|s| s.get(&spec.id))
                    .cloned()
                    .unwrap_or_default();
                let key = format!("source/{}", spec.id);
                if st.expect_by > 0 && ms > st.expect_by {
                    next.insert(
                        key.clone(),
                        Issue {
                            key,
                            title: format!("{} has not reported back", spec.name),
                            detail: "It said it would report by then and has not. The last known issues are retained.".into(),
                            severity: "warning".into(),
                            since: st.expect_by,
                            url: String::new(),
                        },
                    );
                    continue;
                }
                if spec.max_age <= 0 {
                    continue;
                }
                let at = if st.observed == 0 {
                    self.created
                } else {
                    st.observed
                };
                if ms.wrapping_sub(at) > spec.max_age.wrapping_mul(1000) {
                    next.insert(
                        key.clone(),
                        Issue {
                            key,
                            title: format!("{} has stopped reporting", spec.name),
                            detail: "Current status cannot be confirmed. The last known issues are retained.".into(),
                            severity: "warning".into(),
                            since: at.wrapping_add(spec.max_age.wrapping_mul(1000)),
                            url: String::new(),
                        },
                    );
                }
            }
        } else {
            for (key, i) in self.local.iter().flatten() {
                if key.starts_with("source/") {
                    next.insert(key.clone(), i.clone());
                }
            }
        }
        for (key, problem) in self.problems.iter().flatten() {
            let id = format!("protocol/{key}");
            let since = self
                .local
                .as_ref()
                .and_then(|l| l.get(&id))
                .map_or(ms, |old| old.since);
            next.insert(
                id.clone(),
                Issue {
                    key: id,
                    title: "Alert data needs attention".into(),
                    detail: problem.clone(),
                    severity: "critical".into(),
                    since,
                    url: String::new(),
                },
            );
        }
        let mut changed = false;
        let local = self.local.take().unwrap_or_default();
        for (key, old) in &local {
            if !next.contains_key(key) {
                let h = Incident {
                    source: "monitoring".into(),
                    issue: old.clone(),
                    resolved: ms,
                };
                self.history_mut().insert(h.id(), h);
            }
        }
        for (key, i) in &next {
            match local.get(key) {
                Some(old) if rank(&i.severity) <= rank(&old.severity) => {}
                _ => {
                    self.attention = self.attention.wrapping_add(1);
                    changed = true;
                }
            }
        }
        self.local = Some(next);
        self.trim(now);
        changed
    }

    /// Go's `trim`: drops incidents resolved more than `KEEP_DAYS` ago, then keeps the
    /// newest `MAX_HISTORY`.
    pub(crate) fn trim(&mut self, now: &gotime::Time) {
        let cutoff = now
            .add(gotime::Duration(-KEEP_DAYS * 24 * gotime::Duration::HOUR.0))
            .unix_millis();
        let Some(history) = &mut self.history else {
            return;
        };
        history.retain(|_, h| h.resolved >= cutoff);
        if history.len() <= MAX_HISTORY {
            return;
        }
        let mut all: Vec<(String, Incident)> = std::mem::take(history)
            .into_values()
            .map(|h| (h.id(), h))
            .collect();
        all.sort_by(|(aid, a), (bid, b)| b.resolved.cmp(&a.resolved).then_with(|| aid.cmp(bid)));
        all.truncate(MAX_HISTORY);
        *history = all.into_iter().collect();
    }
}

/// The house's always-on monitors, each expected to report within its `max_age`.
pub fn house_sources() -> Vec<SourceSpec> {
    [
        ("homesvc/nas", "Home services", 600),
        ("openbao/nas", "Secret store monitoring", 900),
        ("lights/hubitat", "Light monitoring", 5400),
        ("pcloud-sync/nas", "pCloud sync", 90000),
    ]
    .into_iter()
    .map(|(id, name, max_age)| SourceSpec {
        id: id.into(),
        name: name.into(),
        max_age,
    })
    .collect()
}

/// The jobs each home PC reports as `<prefix>/<pc>`, by the name they show under.
fn pc_source(prefix: &str) -> Option<&'static str> {
    match prefix {
        "home-sync" => Some("Home sync"),
        "event-logs" => Some("Event logs"),
        "alerts" => Some("Alerts"),
        _ => None,
    }
}

/// Go's `HouseCatalog`: the house's monitors, then each PC job source that has reported
/// (`seen`, the state's sources), named "Home sync · nelsonpc", in ID order.
pub fn house_catalog<'a>(seen: impl IntoIterator<Item = &'a String>) -> Catalog {
    let mut sources = house_sources();
    let mut ids: Vec<&String> = seen
        .into_iter()
        .filter(|id| {
            id.split_once('/').is_some_and(|(prefix, pc)| {
                pc_source(prefix).is_some() && !pc.is_empty() && !pc.contains('/')
            })
        })
        .collect();
    ids.sort();
    for id in ids {
        let (prefix, pc) = id.split_once('/').unwrap();
        sources.push(SourceSpec {
            id: id.clone(),
            name: format!("{} · {pc}", pc_source(prefix).unwrap()),
            max_age: 0,
        });
    }
    Catalog {
        sources: Some(sources),
    }
}

/// Go's `ParseCatalog`: a catalog read from its file, refused when it has no sources, or a
/// source without an ID or a name, with a negative age, or twice.
pub fn parse_catalog(b: &[u8]) -> Result<Catalog, Error> {
    let c: Catalog = gojson::unmarshal(b).map_err(|e| Error(e.to_string()))?;
    let sources = c.sources.as_deref().unwrap_or_default();
    if sources.is_empty() {
        return fail("no alert sources are configured");
    }
    let mut ids = BTreeSet::new();
    for s in sources {
        if s.id.is_empty() || s.name.is_empty() || s.max_age < 0 || !ids.insert(s.id.as_str()) {
            return fail("invalid alert source configuration");
        }
    }
    Ok(c)
}

fn object_name(socket: &str) -> String {
    socket.replace(['\\', '/', ':'], "_")
}

/// Go's `ListenerLock`: the mutex that keeps one alerts listener per at server.
pub fn listener_lock(socket: &str) -> String {
    format!(r"Local\at-alerts-{}", object_name(socket))
}

/// Go's `ListenerStop`: the event home-sync sets to ask that listener to exit.
pub fn listener_stop(socket: &str) -> String {
    format!(r"Local\at-alerts-stop-{}", object_name(socket))
}
