// Current alert conditions, kept apart from notification history, in the at.alerts/v1 format, as
// the Go package (alertstate) kept them. The model: the messages and their checks
// (alertstate_decode), the occurrences' IDs, and the history's trimming. The producer's side:
// alertstate_publish keeps a source's current state in its file before putting it where its caller
// says (ix's feed: the house's records), then the occurrences that closed. The state files
// (alertstate_read, alertstate_save, alertstate_atomic), replaced so a reader holding one open never
// stops the writer. The Go package that published to a URL went (SES-1020); it is in this repository's history.
//
// Times are Unix milliseconds. A call that can fail returns a status and fills a struct error,
// worded as the Go package's error was. What a call fills is the caller's: a record is given back
// with decl_drop(&alertstate_<record>_decl, &v), a struct buf with buf_drop.
#ifndef ALERTSTATE_H
#define ALERTSTATE_H

#include "base.h"
#include "decl.h"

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

// One at.alerts/v1 message: a complete snapshot of a source's current conditions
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

// A source's last snapshot.
#define ALERTSTATE_SOURCE(X)                                                                                           \
    X(i64, revision, "revision")                                                                                       \
    X(i64, observed, "observed")                                                                                       \
    X(i64, expect_by, "expectBy", .flags = DECL_OMIT_EMPTY)                                                            \
    X(opt(list(record(alertstate_issue))), issues, "issues")
DECL_RECORD(alertstate_source, ALERTSTATE_SOURCE);

// The alerts listener's state, as the last one wrote it (ix's feed reads it once): each source's current
// conditions, closed occurrences (by their ID), the listener's own monitoring conditions, the data problems it
// found, and how often attention was called. The maps are lists in key order (decl's map); problems is left out
// when empty.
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

// What a publisher keeps in its file: the revision last kept, the conditions current then, and
// the closed occurrences not yet put.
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

// Go's trim: drops incidents resolved more than ALERTSTATE_KEEP_DAYS before now_ms, then keeps the
// newest ALERTSTATE_MAX_HISTORY.
void alertstate_trim(struct alertstate_state *s, int64_t now_ms);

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

// ---- The publisher

// Where a publisher puts a source's conditions: its complete current conditions (count of them, each with its
// start) and the occurrences that closed (closed_count), together. status_ok once they are there; anything else,
// with why in err, leaves them held in the publisher's file for its next publish.
typedef enum status alertstate_put_fn(void *ctx, str source, const struct alertstate_issue *current, size_t count,
                                      const struct alertstate_incident *closed, size_t closed_count,
                                      struct error *err);

// Where a publisher whose state isn't in a file takes it back: the source's conditions as its put last left them
// current, each with its start, pushed onto out->current (DECL_PUSH, the heap's), which comes empty and is the
// publisher's to drop. ix's feed: the house's records (feeds_conditions_get), so a source that moves from PC to PC with
// a lease keeps each condition's start. status_ok with none for a source that has none; anything else, with why in
// err, publishes nothing.
typedef enum status alertstate_get_fn(void *ctx, str source, struct alertstate_published *out, struct error *err);

// A source publishing its conditions, put by put(put_ctx, ...): its state kept in file; or, with get and file "", taken
// back from where put puts it (get(get_ctx, ...)); or both, for one that publishes also while that can't be reached: what
// get answers is the state then, and the file holds what didn't come there. now nullptr is the system's clock (Unix milliseconds), else called
// with now_ctx.
struct alertstate_publisher {
    str file;
    str source;
    alertstate_put_fn *put;
    void *put_ctx;
    int64_t (*now)(void *now_ctx);
    void *now_ctx;
    alertstate_get_fn *get;
    void *get_ctx;
};

// Go's Publish, put where the publisher says: keeps issues as the source's current state in its file before putting
// anything (a condition of a key it had keeps its start), then puts the complete current state with every closed
// occurrence held, which leave the file once put took them. A put that fails leaves them held, and the next publish
// puts them. With get, the state before is get's and nothing is kept in a file: a condition that ended is closed by the
// put that leaves it out, and one a put refused is closed by the next, which finds it still current where it was put.
// With both, where neither get nor the file says what was current, a publish of none fails, with get's reason: it is to be
// made again. A file that is lost, damaged or can't be written (a full disk) stops nothing, and one another
// PC closed there is over: the same key given again is a new occurrence.
STATUS enum status alertstate_publish(const struct alertstate_publisher *p, const struct alertstate_issue *issues,
                                      size_t count, struct error *err);

#endif
