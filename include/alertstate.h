// Current alert conditions, kept apart from notification history, in the at.alerts/v1 format, as
// the Go package (alertstate) keeps them. The model: the messages and their checks
// (alertstate_decode), the listener's state and how messages fold into it
// (alertstate_apply_batch, alertstate_reconcile), the house's catalog and the listener's object
// names. The producer's side: alertstate_publish keeps current state in its file before sending
// the latest complete snapshot, then the occurrences that closed. The state files (alertstate_read,
// alertstate_save, alertstate_atomic, alertstate_read_catalog), replaced so a viewer holding one
// open never stops the listener, and the listener's stop event (alertstate_stop_requested,
// alertstate_request_stop). The Go package beside it stays until its last Go user has converted
// (ORD-122).
//
// Times are Unix milliseconds. A call that can fail returns a status and fills a struct error,
// worded as the Go package's error is. What a call fills is the caller's: a record is given back
// with decl_drop(&alertstate_<record>_decl, &v), a struct buf with buf_drop.
#ifndef ALERTSTATE_H
#define ALERTSTATE_H

#include "base.h"
#include "decl.h"
#include "netclient.h"

#define ALERTSTATE_SCHEMA "at.alerts/v1"
// The most closed occurrences a state keeps.
#define ALERTSTATE_MAX_HISTORY 10000
// How long a closed occurrence is kept.
#define ALERTSTATE_KEEP_DAYS 30
// The largest message, in bytes.
#define ALERTSTATE_MAX_MESSAGE ((size_t)256 * 1024)

// ---- The records, read and written as Go's encoding/json does (a nil list or map as null)

// One condition. since, in Unix milliseconds, identifies an occurrence of it.
#define ALERTSTATE_ISSUE(X)                                                                                            \
    X(string, key, "key")                                                                                              \
    X(string, title, "title")                                                                                          \
    X(string, detail, "detail", .flags = DECL_OMIT_EMPTY)                                                              \
    X(string, severity, "severity")                                                                                    \
    X(i64, since, "since")                                                                                             \
    X(string, url, "url", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(alertstate_issue, ALERTSTATE_ISSUE);

// A closed occurrence of a condition.
#define ALERTSTATE_INCIDENT(X)                                                                                         \
    X(string, source, "source")                                                                                        \
    X(record(alertstate_issue), issue, "issue")                                                                        \
    X(i64, resolved, "resolved")
DECL_RECORD(alertstate_incident, ALERTSTATE_INCIDENT);

// One message on the alert-state topic: a complete snapshot of a source's current conditions
// (kind "snapshot"), or one resolved incident (kind "resolved"). expect_by is when a job source
// going dark says to hear from it again; passing it with no newer snapshot is a monitoring issue.
#define ALERTSTATE_MESSAGE(X)                                                                                          \
    X(string, schema, "schema")                                                                                        \
    X(string, kind, "kind")                                                                                            \
    X(string, source, "source")                                                                                        \
    X(i64, revision, "revision")                                                                                       \
    X(i64, observed, "observed")                                                                                       \
    X(i64, expect_by, "expectBy", .flags = DECL_OMIT_EMPTY)                                                            \
    X(opt(list(record(alertstate_issue))), issues, "issues")                                                           \
    X(opt(record(alertstate_incident)), incident, "incident", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(alertstate_message, ALERTSTATE_MESSAGE);

// A source the listener expects. A zero max_age is a job's result, not an always-on monitor.
#define ALERTSTATE_SOURCE_SPEC(X)                                                                                      \
    X(string, id, "id")                                                                                                \
    X(string, name, "name")                                                                                            \
    X(i64, max_age, "max_age_seconds")
DECL_RECORD(alertstate_source_spec, ALERTSTATE_SOURCE_SPEC);

#define ALERTSTATE_CATALOG(X) X(opt(list(record(alertstate_source_spec))), sources, "sources")
DECL_RECORD(alertstate_catalog, ALERTSTATE_CATALOG);

// A source's last snapshot.
#define ALERTSTATE_SOURCE(X)                                                                                           \
    X(i64, revision, "revision")                                                                                       \
    X(i64, observed, "observed")                                                                                       \
    X(i64, expect_by, "expectBy", .flags = DECL_OMIT_EMPTY)                                                            \
    X(opt(list(record(alertstate_issue))), issues, "issues")
DECL_RECORD(alertstate_source, ALERTSTATE_SOURCE);

// The listener's state: each source's current conditions, closed occurrences (by their ID), the
// listener's own monitoring conditions, the data problems it found, and how often attention was
// called. The maps are lists in key order (decl's map); problems is left out when empty.
#define ALERTSTATE_STATE(X)                                                                                            \
    X(i64, version, "version")                                                                                         \
    X(i64, created, "created")                                                                                         \
    X(string, cursor, "cursor")                                                                                        \
    X(opt(map(record(alertstate_source))), sources, "sources")                                                         \
    X(opt(map(record(alertstate_incident))), history, "history")                                                       \
    X(opt(map(record(alertstate_issue))), local, "local")                                                              \
    X(map(string), problems, "problems", .flags = DECL_OMIT_EMPTY)                                                     \
    X(u64, attention, "attention")
DECL_RECORD(alertstate_state, ALERTSTATE_STATE);

// What a publisher keeps in its file: the revision last sent, the conditions current then, and
// the closed occurrences not yet sent.
#define ALERTSTATE_PUBLISHED(X)                                                                                        \
    X(i64, revision, "revision")                                                                                       \
    X(opt(list(record(alertstate_issue))), current, "current")                                                         \
    X(opt(list(record(alertstate_incident))), pending, "pending")
DECL_RECORD(alertstate_published, ALERTSTATE_PUBLISHED);

// ---- The model

// An occurrence's ID: hex of the first half of the SHA-256 of its source, key and start, appended
// to out.
void alertstate_id(str source, const struct alertstate_issue *i, struct buf *out);
// An incident's ID: alertstate_id of its source and issue.
void alertstate_incident_id(const struct alertstate_incident *h, struct buf *out);

// Go's Text: control characters become spaces, and runs of white space one space, none at the
// ends; a byte that isn't UTF-8 becomes U+FFFD, as Go's strings.Map writes it. Appended to out.
void alertstate_text(str s, struct buf *out);

// Go's Rank: critical (2) above everything else (1).
int alertstate_rank(str severity);

// Go's New: an empty state made at now_ms, into *s, which owns nothing yet.
void alertstate_new_state(int64_t now_ms, struct alertstate_state *s);

// Go's Decode: reads a message into *m (which owns nothing yet), refusing one that isn't a valid
// at.alerts/v1 message, and cleans its conditions' text. On failure *m owns nothing.
STATUS enum status alertstate_decode(str b, struct alertstate_message *m, struct error *err);

// The message as Go's json.Marshal writes it, appended to out.
void alertstate_message_json(const struct alertstate_message *m, struct buf *out);

// Go's ApplyBatch: folds the messages in, then decides attention, so an old failure followed by
// its recovery in the replay never reopens the alerts window. A non-empty cursor is kept. True
// when a condition is new or rose in severity.
bool alertstate_apply_batch(struct alertstate_state *s, const struct alertstate_message *messages, size_t count,
                            str cursor, int64_t now_ms);

// Go's Reconcile: the listener's own monitoring conditions, from whether alerts are arriving
// (connected, down_since and detail), which of the catalog's sources are late, and which data
// needs attention (problems). True when a condition is new or rose in severity.
bool alertstate_reconcile(struct alertstate_state *s, const struct alertstate_catalog *c, bool connected,
                          int64_t down_since, str detail, int64_t now_ms);

// Go's trim: drops incidents resolved more than ALERTSTATE_KEEP_DAYS before now_ms, then keeps the
// newest ALERTSTATE_MAX_HISTORY.
void alertstate_trim(struct alertstate_state *s, int64_t now_ms);

// ---- The catalog

// One of the house's always-on monitors, expected to report within max_age seconds.
struct alertstate_house_source {
    const char *id;
    const char *name;
    int64_t max_age;
};
extern const struct alertstate_house_source alertstate_house_sources[];
extern const size_t alertstate_house_source_count;

// Go's HouseCatalog: the house's monitors, then each PC job source in seen's sources (nullptr for
// none), named "Home sync · nelsonpc", in ID order. Into *c, which owns nothing yet.
void alertstate_house_catalog(const struct alertstate_state *seen, struct alertstate_catalog *c);

// Go's ParseCatalog: a catalog read from its file's text, refused when it has no sources, or a
// source without an ID or a name, with a negative age, or twice.
STATUS enum status alertstate_parse_catalog(str b, struct alertstate_catalog *c, struct error *err);

// ---- The state files

// Go's Read: the listener's state at path, a new one made at now_ms when there is none, trimmed to
// now_ms. A file that isn't a whole state, or holds a source or an incident that isn't a valid
// message, is an error, never an empty state. Where several are invalid, the first by key is named.
STATUS enum status alertstate_read(str path, int64_t now_ms, struct alertstate_state *s, struct error *err);

// Go's Save: v, of the type given, as Go's json.Marshal writes it, replacing path whole.
STATUS enum status alertstate_save(str path, const struct decl_type *type, const void *v, struct error *err);

// Go's Atomic: b written to a new file beside path (its folder made if missing), then renamed over
// path, so a reader sees the old file or the new one, never part of one, and a reader holding it
// open doesn't stop the replacement.
STATUS enum status alertstate_atomic(str path, str b, struct error *err);

// Go's ReadCatalog: the catalog file at path, checked as alertstate_parse_catalog checks it.
STATUS enum status alertstate_read_catalog(str path, struct alertstate_catalog *c, struct error *err);

// ---- The publisher

// A source publishing its conditions: its state kept in file, sent to ntfy through its door (doors.h) signed in with
// token, or to a test's stand-in on loopback at stand_in. token is the ntfy token itself, which the caller reads
// where it keeps it (ix/secrets' home/ntfy/token, for most); white space around it is let go. client nullptr is
// netclient's shared client, and now nullptr the system's clock (Unix milliseconds), as the Go's nil fields are.
struct alertstate_publisher {
    str file;
    str source;
    uint16_t stand_in;
    str token;
    struct netclient_client *client;
    int64_t (*now)(void *now_ctx);
    void *now_ctx;
    // See the message's expect_by.
    int64_t expect_by;
};

// Go's Publish: keeps issues as the source's current state before sending anything, sends the
// latest complete snapshot, then up to 10 closed occurrences, each kept off the file once ntfy has
// taken it. cancel (nullptr for none) is the Go's context.
STATUS enum status alertstate_publish(const struct alertstate_publisher *p, struct netclient_cancel *cancel,
                                      const struct alertstate_issue *issues, size_t count, struct error *err);

// ---- The listener's names and stop event

// Go's ListenerLock: the mutex that keeps one alerts listener per at server, appended to out.
void alertstate_listener_lock(str socket, struct buf *out);
// Go's ListenerStop: the event home-sync sets to ask that listener to exit, appended to out.
void alertstate_listener_stop(str socket, struct buf *out);

// Go's StopRequested: makes the listener's stop event for socket and gives a cancel (*out, the
// caller's to netclient_cancel_unref) that ends when alertstate_request_stop sets it. Only the
// holder of the listener's lock calls it, so a set left from an earlier listener is cleared.
// Windows only, as the Go's.
STATUS enum status alertstate_stop_requested(str socket, struct netclient_cancel **out, struct error *err);

// Go's RequestStop: asks the listener for socket to exit. *sent is false when no listener has a
// stop event: none runs, or one older than TMUX-101 does. Where the Go answers true with the
// error of a failed set, this answers the error.
STATUS enum status alertstate_request_stop(str socket, bool *sent, struct error *err);

#endif
