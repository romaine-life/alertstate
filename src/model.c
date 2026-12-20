// Current conditions, kept apart from notification history (Go's model.go): the at.alerts/v1
// messages and their checks, the occurrences' IDs, and the history's trimming.
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "base/utf8.h"
#include "internal.h"

DECL_DESCRIBE(alertstate_issue, ALERTSTATE_ISSUE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_incident, ALERTSTATE_INCIDENT, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_message, ALERTSTATE_MESSAGE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_source, ALERTSTATE_SOURCE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_state, ALERTSTATE_STATE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_published, ALERTSTATE_PUBLISHED, .defaulted = true, .null_empty = true);

static struct buf buf_of(str text) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, text);
    return b;
}

// ---- Maps

// Where key is in the map, or where it would go; *found says which.
static size_t map_at(const void *items, size_t len, size_t size, str key, bool *found) {
    *found = false;
    size_t lo = 0, hi = len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const struct buf *at = (const struct buf *)&((const char *)items)[mid * size];
        int c = str_compare(buf_str(at), key);
        if (c == 0) {
            *found = true;
            return mid;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

void *alertstate_map_find_(const void *items, size_t len, size_t size, str key) {
    bool found;
    size_t at = map_at(items, len, size, key, &found);
    return found ? (void *)&((const char *)items)[at * size] : nullptr;
}

void *alertstate_map_entry_(struct allocator **a, void *items, size_t *len, size_t *cap, size_t size, size_t align,
                            str key, bool *added) {
    bool found;
    size_t i = map_at(*(char **)items, *len, size, key, &found);
    *added = !found;
    if (!found) {
        (void)decl_list_push_(a, items, len, cap, size, align, alloc_heap());
    }
    char *base = *(char **)items;
    if (base == nullptr) {
        fault("alertstate: a map entry has no items");
    }
    char *at = &base[i * size];
    if (!found) {
        memmove(&base[(i + 1) * size], at, (*len - 1 - i) * size);
        memset(at, 0, size);
        *(struct buf *)at = buf_of(key);
    }
    return at;
}

// ---- Copies

static void buf_copy_into(struct buf *to, const struct buf *from) {
    *to = buf_of(buf_str(from));
}

void alertstate_issue_copy(const struct alertstate_issue *from, struct alertstate_issue *to) {
    buf_copy_into(&to->key, &from->key);
    buf_copy_into(&to->title, &from->title);
    buf_copy_into(&to->detail, &from->detail);
    buf_copy_into(&to->severity, &from->severity);
    to->since = from->since;
    buf_copy_into(&to->url, &from->url);
}

void alertstate_incident_copy(const struct alertstate_incident *from, struct alertstate_incident *to) {
    buf_copy_into(&to->source, &from->source);
    alertstate_issue_copy(&from->issue, &to->issue);
    to->resolved = from->resolved;
}

// ---- Runes and Go's text

// Unicode's control characters (Cc), as Rust's char::is_control.
static bool is_control(uint32_t r) {
    return r < 0x20 || (r >= 0x7F && r <= 0x9F);
}

void alertstate_text(str s, struct buf *out) {
    bool gap = false, any = false;
    size_t at = 0;
    while (at < s.len) {
        uint32_t r = gotext_next_rune(s, &at);
        if (is_control(r) || utf8_is_space(r)) {
            gap = any;
            continue;
        }
        if (gap) {
            buf_put_byte(out, ' ');
            gap = false;
        }
        gotext_put_rune(out, r);
        any = true;
    }
}

void alertstate_marshal(const struct decl_type *type, const void *v, struct buf *out) {
    struct buf serde;
    buf_init(&serde, alloc_heap());
    decl_json_write(type, v, decl_json_compact, &serde);
    gotext_json_escape(buf_str(&serde), out);
    buf_drop(&serde);
}

void alertstate_message_json(const struct alertstate_message *m, struct buf *out) {
    alertstate_marshal(&alertstate_message_decl, m, out);
}

// ---- IDs

void alertstate_id(str source, const struct alertstate_issue *i, struct buf *out) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_format(&text, "%.*s\n%.*s\n%" PRId64, ALERTSTATE_S(source), ALERTSTATE_S(buf_str(&i->key)), i->since);
    struct sha256_digest hash = sha256_str(buf_str(&text));
    buf_drop(&text);
    for (size_t k = 0; k < 16; k++) {
        buf_format(out, "%02x", hash.bytes[k]);
    }
}

void alertstate_incident_id(const struct alertstate_incident *h, struct buf *out) {
    alertstate_id(buf_str(&h->source), &h->issue, out);
}

// ---- The model

int alertstate_rank(str severity) {
    return str_eq(severity, STR("critical")) ? 2 : 1;
}

void alertstate_new_state(int64_t now_ms, struct alertstate_state *s) {
    *s = (struct alertstate_state){};
    s->version = 1;
    s->created = now_ms;
    s->cursor = buf_of(STR("all"));
    s->sources.some = true;
    s->history.some = true;
    s->local.some = true;
}

static void text_in_place(struct buf *b) {
    struct buf out;
    buf_init(&out, alloc_heap());
    alertstate_text(buf_str(b), &out);
    buf_drop(b);
    *b = out;
}

void alertstate_issue_clean(struct alertstate_issue *i) {
    text_in_place(&i->key);
    text_in_place(&i->title);
    text_in_place(&i->detail);
    text_in_place(&i->url);
    if (i->severity.len == 0) {
        // A field the JSON didn't have is a buf without an allocator.
        buf_drop(&i->severity);
        i->severity = buf_of(STR("warning"));
    }
}

static bool issue_valid(const struct alertstate_issue *i) {
    str severity = buf_str(&i->severity);
    return i->key.len > 0 && i->title.len > 0 && i->since > 0 &&
           (str_eq(severity, STR("warning")) || str_eq(severity, STR("critical")));
}

STATUS static enum status refuse(struct alertstate_message *m, struct error *err, const char *why) {
    decl_drop(&alertstate_message_decl, m);
    *m = (struct alertstate_message){};
    error_set(err, "%s", why);
    return status_failed;
}

// Whether the source is as Text would write it.
static bool clean_already(str s) {
    struct buf cleaned;
    buf_init(&cleaned, alloc_heap());
    alertstate_text(s, &cleaned);
    bool same = str_eq(buf_str(&cleaned), s);
    buf_drop(&cleaned);
    return same;
}

enum status alertstate_decode(str b, struct alertstate_message *m, struct error *err) {
    *m = (struct alertstate_message){};
    if (b.len > ALERTSTATE_MAX_MESSAGE) {
        error_set(err, "alert state exceeds %zu bytes", ALERTSTATE_MAX_MESSAGE);
        return status_failed;
    }
    if (decl_json_read(&alertstate_message_decl, b, m, alloc_heap(), err) != status_ok) {
        *m = (struct alertstate_message){};
        return status_failed;
    }
    str source = buf_str(&m->source);
    if (!str_eq(buf_str(&m->schema), STR(ALERTSTATE_SCHEMA)) || !clean_already(source) || source.len == 0 ||
        source.len > 150 || m->revision < 1 || m->observed < 1) {
        return refuse(m, err, "alert source sent an invalid state envelope");
    }
    str kind = buf_str(&m->kind);
    if (str_eq(kind, STR("snapshot"))) {
        if (!m->issues.some) {
            return refuse(m, err, "a complete snapshot requires an explicit issues array");
        }
        alertstate_issue_list *issues = &m->issues.value;
        if (issues->len > 1024) {
            return refuse(m, err, "too many current conditions");
        }
        for (size_t i = 0; i < issues->len; i++) {
            alertstate_issue_clean(&issues->items[i]);
            bool repeated = false;
            for (size_t k = 0; k < i && !repeated; k++) {
                repeated = str_eq(buf_str(&issues->items[k].key), buf_str(&issues->items[i].key));
            }
            if (!issue_valid(&issues->items[i]) || repeated) {
                return refuse(m, err, "invalid or duplicate condition key");
            }
        }
    } else if (str_eq(kind, STR("resolved"))) {
        if (!m->incident.some || !str_eq(buf_str(&m->incident.value.source), source)) {
            return refuse(m, err, "invalid resolved incident");
        }
        struct alertstate_incident *h = &m->incident.value;
        alertstate_issue_clean(&h->issue);
        if (!issue_valid(&h->issue) || h->resolved < h->issue.since) {
            return refuse(m, err, "invalid incident times");
        }
    } else {
        struct buf quoted;
        buf_init(&quoted, alloc_heap());
        gotext_quote(kind, &quoted);
        decl_drop(&alertstate_message_decl, m);
        *m = (struct alertstate_message){};
        error_set(err, "unknown alert state kind %.*s", ALERTSTATE_S(buf_str(&quoted)));
        buf_drop(&quoted);
        return status_failed;
    }
    return status_ok;
}


typedef typeof(*((alertstate_history_map *)nullptr)->items) history_entry;

// Newest first, then by ID.
static int newest_first(const void *x, const void *y) {
    const history_entry *a = x, *b = y;
    if (a->value.resolved != b->value.resolved) {
        return a->value.resolved > b->value.resolved ? -1 : 1;
    }
    return str_compare(buf_str(&a->key), buf_str(&b->key));
}

static int by_key(const void *x, const void *y) {
    const history_entry *a = x, *b = y;
    return str_compare(buf_str(&a->key), buf_str(&b->key));
}

static void entry_drop(history_entry *e) {
    buf_drop(&e->key);
    decl_drop(&alertstate_incident_decl, &e->value);
}

void alertstate_trim(struct alertstate_state *s, int64_t now_ms) {
    int64_t cutoff = now_ms - (int64_t)ALERTSTATE_KEEP_DAYS * 24 * 60 * 60 * 1000;
    if (!s->history.some) {
        return;
    }
    alertstate_history_map *history = &s->history.value;
    size_t kept = 0;
    for (size_t i = 0; i < history->len; i++) {
        if (history->items[i].value.resolved >= cutoff) {
            history->items[kept++] = history->items[i];
        } else {
            entry_drop(&history->items[i]);
        }
    }
    history->len = kept;
    if (history->len <= ALERTSTATE_MAX_HISTORY) {
        return;
    }
    // A map's keys are its incidents' IDs (alertstate_read checks them), so they order ties as the
    // Go's recomputed IDs do.
    qsort(history->items, history->len, sizeof history->items[0], newest_first);
    for (size_t i = ALERTSTATE_MAX_HISTORY; i < history->len; i++) {
        entry_drop(&history->items[i]);
    }
    history->len = ALERTSTATE_MAX_HISTORY;
    qsort(history->items, history->len, sizeof history->items[0], by_key);
}
