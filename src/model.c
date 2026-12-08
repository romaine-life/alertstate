// Current conditions, kept apart from notification history (Go's model.go, catalog.go and
// listener.go's names): the at.alerts/v1 messages, their checks, and the state the alerts listener
// folds them into.
#include <inttypes.h>
#include <psa/crypto.h>
#include <stdlib.h>
#include <string.h>

#include "internal.h"

DECL_DESCRIBE(alertstate_issue, ALERTSTATE_ISSUE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_incident, ALERTSTATE_INCIDENT, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_message, ALERTSTATE_MESSAGE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_source_spec, ALERTSTATE_SOURCE_SPEC, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_catalog, ALERTSTATE_CATALOG, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_source, ALERTSTATE_SOURCE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_state, ALERTSTATE_STATE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(alertstate_published, ALERTSTATE_PUBLISHED, .defaulted = true, .null_empty = true);

// The arithmetic Go's int64 does, wrapping where it overflows.
static int64_t wrapping_add(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a + (uint64_t)b);
}

static int64_t wrapping_sub(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a - (uint64_t)b);
}

static int64_t wrapping_mul(int64_t a, int64_t b) {
    return (int64_t)((uint64_t)a * (uint64_t)b);
}

static void set_text(struct buf *b, str text) {
    if (b->a == nullptr) {
        // A field the JSON didn't have.
        buf_init(b, alloc_heap());
    }
    buf_clear(b);
    buf_put(b, text);
}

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

// UTF-8's next rune of s at *at, moving *at past it: a byte that doesn't start a valid encoding is
// U+FFFD and one byte, as Go's range over a string reads it.
static uint32_t next_rune(str s, size_t *at) {
    size_t i = *at;
    unsigned char b0 = (unsigned char)s.ptr[i];
    if (b0 < 0x80) {
        *at = i + 1;
        return b0;
    }
    size_t n;
    uint32_t r, least;
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        n = 2;
        r = b0 & 0x1Fu;
        least = 0x80;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        n = 3;
        r = b0 & 0x0Fu;
        least = 0x800;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        n = 4;
        r = b0 & 0x07u;
        least = 0x10000;
    } else {
        *at = i + 1;
        return 0xFFFD;
    }
    if (i + n > s.len) {
        *at = i + 1;
        return 0xFFFD;
    }
    for (size_t k = 1; k < n; k++) {
        unsigned char b = (unsigned char)s.ptr[i + k];
        if ((b & 0xC0) != 0x80) {
            *at = i + 1;
            return 0xFFFD;
        }
        r = (r << 6) | (b & 0x3Fu);
    }
    if (r < least || r > 0x10FFFF || (r >= 0xD800 && r <= 0xDFFF)) {
        *at = i + 1;
        return 0xFFFD;
    }
    *at = i + n;
    return r;
}

static void put_rune(struct buf *out, uint32_t r) {
    if (r < 0x80) {
        buf_put_byte(out, (char)r);
    } else if (r < 0x800) {
        buf_put_byte(out, (char)(0xC0 | (r >> 6)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    } else if (r < 0x10000) {
        buf_put_byte(out, (char)(0xE0 | (r >> 12)));
        buf_put_byte(out, (char)(0x80 | ((r >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    } else {
        buf_put_byte(out, (char)(0xF0 | (r >> 18)));
        buf_put_byte(out, (char)(0x80 | ((r >> 12) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | ((r >> 6) & 0x3F)));
        buf_put_byte(out, (char)(0x80 | (r & 0x3F)));
    }
}

// Unicode's control characters (Cc), as Rust's char::is_control.
static bool is_control(uint32_t r) {
    return r < 0x20 || (r >= 0x7F && r <= 0x9F);
}

// Unicode's White_Space, as Go's unicode.IsSpace.
static bool is_space(uint32_t r) {
    switch (r) {
    case '\t':
    case '\n':
    case '\v':
    case '\f':
    case '\r':
    case ' ':
    case 0x85:
    case 0xA0:
    case 0x1680:
    case 0x2028:
    case 0x2029:
    case 0x202F:
    case 0x205F:
    case 0x3000:
        return true;
    default:
        return r >= 0x2000 && r <= 0x200A;
    }
}

void alertstate_text(str s, struct buf *out) {
    bool gap = false, any = false;
    size_t at = 0;
    while (at < s.len) {
        uint32_t r = next_rune(s, &at);
        if (is_control(r) || is_space(r)) {
            gap = any;
            continue;
        }
        if (gap) {
            buf_put_byte(out, ' ');
            gap = false;
        }
        put_rune(out, r);
        any = true;
    }
}

str alertstate_trim_space(str s) {
    size_t from = 0, end = 0, at = 0;
    bool any = false;
    while (at < s.len) {
        size_t start = at;
        if (!is_space(next_rune(s, &at))) {
            from = any ? from : start;
            end = at;
            any = true;
        }
    }
    return str_slice(s, from, end - from);
}

void alertstate_go_json(str in, struct buf *out) {
    for (size_t i = 0; i < in.len; i++) {
        unsigned char b = (unsigned char)in.ptr[i];
        if (b == '<' || b == '>' || b == '&') {
            buf_format(out, "\\u00%02x", b);
        } else if (b == 0xE2 && i + 2 < in.len && (unsigned char)in.ptr[i + 1] == 0x80 &&
                   ((unsigned char)in.ptr[i + 2] == 0xA8 || (unsigned char)in.ptr[i + 2] == 0xA9)) {
            buf_put(out, (unsigned char)in.ptr[i + 2] == 0xA8 ? STR("\\u2028") : STR("\\u2029"));
            i += 2;
        } else {
            buf_put_byte(out, (char)b);
        }
    }
}

void alertstate_marshal(const struct decl_type *type, const void *v, struct buf *out) {
    struct buf serde;
    buf_init(&serde, alloc_heap());
    decl_json_write(type, v, decl_json_compact, &serde);
    alertstate_go_json(buf_str(&serde), out);
    buf_drop(&serde);
}

void alertstate_message_json(const struct alertstate_message *m, struct buf *out) {
    alertstate_marshal(&alertstate_message_decl, m, out);
}

// Whether Go's strconv.IsPrint holds for a rune past ASCII: letters, marks, numbers, punctuation
// and symbols. Unicode's spaces, format characters, private use and the noncharacters aren't; a
// code point Unicode hasn't assigned is taken as printable (Go's tables know which those are).
static bool printable(uint32_t r) {
    if (r <= 0xA0 || r == 0xAD || r == 0x1680 || r == 0x061C || r == 0x06DD || r == 0x070F || r == 0x180E ||
        r == 0xFEFF) {
        return false;
    }
    if ((r >= 0x0600 && r <= 0x0605) || (r >= 0x2000 && r <= 0x200F) || (r >= 0x2028 && r <= 0x202F) ||
        (r >= 0x205F && r <= 0x206F) || r == 0x3000 || (r >= 0xD800 && r <= 0xF8FF) ||
        (r >= 0xFDD0 && r <= 0xFDEF) || (r >= 0xFFF9 && r <= 0xFFFB) || (r & 0xFFFE) == 0xFFFE ||
        r >= 0xF0000 || (r >= 0xE0000 && r <= 0xE007F)) {
        return false;
    }
    return true;
}

// Go's strconv.Quote of s, appended to out.
static void go_quote(str s, struct buf *out) {
    buf_put_byte(out, '"');
    size_t at = 0;
    while (at < s.len) {
        size_t from = at;
        uint32_t r = next_rune(s, &at);
        if (r == 0xFFFD && at == from + 1 && (unsigned char)s.ptr[from] >= 0x80) {
            buf_format(out, "\\x%02x", (unsigned char)s.ptr[from]);
            continue;
        }
        if (r == '"' || r == '\\') {
            buf_put_byte(out, '\\');
            buf_put_byte(out, (char)r);
        } else if (r >= 0x20 && r < 0x7F) {
            buf_put_byte(out, (char)r);
        } else if (r >= 0x80 && printable(r)) {
            put_rune(out, r);
        } else if (r == '\a') {
            buf_put(out, STR("\\a"));
        } else if (r == '\b') {
            buf_put(out, STR("\\b"));
        } else if (r == '\f') {
            buf_put(out, STR("\\f"));
        } else if (r == '\n') {
            buf_put(out, STR("\\n"));
        } else if (r == '\r') {
            buf_put(out, STR("\\r"));
        } else if (r == '\t') {
            buf_put(out, STR("\\t"));
        } else if (r == '\v') {
            buf_put(out, STR("\\v"));
        } else if (r < ' ' || r == 0x7F) {
            buf_format(out, "\\x%02x", (unsigned)r);
        } else if (r < 0x10000) {
            buf_format(out, "\\u%04x", (unsigned)r);
        } else {
            buf_format(out, "\\U%08x", (unsigned)r);
        }
    }
    buf_put_byte(out, '"');
}

// ---- IDs

static void sha256(str text, uint8_t hash[32]) {
    struct error err;
    if (netclient_crypto_start(&err) != status_ok) {
        fault("alertstate: %s", err.text);
    }
    size_t len = 0;
    psa_status_t done = psa_hash_compute(PSA_ALG_SHA_256, (const uint8_t *)text.ptr, text.len, hash, 32, &len);
    if (done != PSA_SUCCESS || len != 32) {
        fault("alertstate: psa_hash_compute: %d", (int)done);
    }
}

void alertstate_id(str source, const struct alertstate_issue *i, struct buf *out) {
    struct buf text;
    buf_init(&text, alloc_heap());
    buf_format(&text, "%.*s\n%.*s\n%" PRId64, ALERTSTATE_S(source), ALERTSTATE_S(buf_str(&i->key)), i->since);
    uint8_t hash[32];
    sha256(buf_str(&text), hash);
    buf_drop(&text);
    for (size_t k = 0; k < 16; k++) {
        buf_format(out, "%02x", hash[k]);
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
        go_quote(kind, &quoted);
        decl_drop(&alertstate_message_decl, m);
        *m = (struct alertstate_message){};
        error_set(err, "unknown alert state kind %.*s", ALERTSTATE_S(buf_str(&quoted)));
        buf_drop(&quoted);
        return status_failed;
    }
    return status_ok;
}

// ---- The state

// Puts the incident (a copy) into history by its ID: over one there when replace, else only when
// none is.
static void history_put(struct alertstate_state *s, const struct alertstate_incident *h, bool replace) {
    s->history.some = true;
    alertstate_history_map *history = &s->history.value;
    struct buf id;
    buf_init(&id, alloc_heap());
    alertstate_incident_id(h, &id);
    bool added;
    typeof(history->items) e = ALERTSTATE_MAP_ENTRY(*history, buf_str(&id), &added);
    buf_drop(&id);
    if (!added && !replace) {
        return;
    }
    if (!added) {
        decl_drop(&alertstate_incident_decl, &e->value);
        e->value = (struct alertstate_incident){};
    }
    alertstate_incident_copy(h, &e->value);
}

static const struct alertstate_source *source_of(const struct alertstate_state *s, str source) {
    if (!s->sources.some) {
        return nullptr;
    }
    typeof(s->sources.value.items) e = ALERTSTATE_MAP_FIND(s->sources.value, source);
    return e != nullptr ? &e->value : nullptr;
}

// Whether id is among count IDs.
static bool among(const struct buf *ids, size_t count, str id) {
    for (size_t i = 0; i < count; i++) {
        if (str_eq(buf_str(&ids[i]), id)) {
            return true;
        }
    }
    return false;
}

static void apply(struct alertstate_state *s, const struct alertstate_message *m, int64_t now_ms) {
    if (str_eq(buf_str(&m->kind), STR("resolved"))) {
        if (m->incident.some) {
            history_put(s, &m->incident.value, true);
        }
        return;
    }
    str source = buf_str(&m->source);
    const struct alertstate_source *previous = source_of(s, source);
    if ((previous != nullptr ? previous->revision : 0) >= m->revision) {
        return;
    }
    size_t count = m->issues.some ? m->issues.value.len : 0;
    struct buf *next = count > 0 ? ALLOC(alloc_heap(), struct buf, count) : nullptr;
    for (size_t i = 0; i < count; i++) {
        buf_init(&next[i], alloc_heap());
        alertstate_id(source, &m->issues.value.items[i], &next[i]);
    }
    if (previous != nullptr && previous->issues.some) {
        const struct alertstate_issue *before = previous->issues.value.items;
        for (size_t i = 0; i < previous->issues.value.len; i++) {
            struct buf id;
            buf_init(&id, alloc_heap());
            alertstate_id(source, &before[i], &id);
            if (!among(next, count, buf_str(&id))) {
                struct alertstate_incident h = {
                    .source = buf_of(source),
                    .resolved = m->observed,
                };
                alertstate_issue_copy(&before[i], &h.issue);
                history_put(s, &h, false);
                decl_drop(&alertstate_incident_decl, &h);
            }
            buf_drop(&id);
        }
    }
    for (size_t i = 0; i < count; i++) {
        buf_drop(&next[i]);
    }
    if (next != nullptr) {
        ALLOC_DROP(alloc_heap(), next, count);
    }
    s->sources.some = true;
    alertstate_source_map *sources = &s->sources.value;
    bool added;
    typeof(sources->items) e = ALERTSTATE_MAP_ENTRY(*sources, source, &added);
    if (!added) {
        decl_drop(&alertstate_source_decl, &e->value);
    }
    struct alertstate_source *st = &e->value;
    *st = (struct alertstate_source){
        .revision = m->revision,
        .observed = m->observed,
        .expect_by = m->expect_by,
    };
    if (m->issues.some) {
        st->issues.some = true;
        ALERTSTATE_ISSUES_COPY(m->issues.value, st->issues.value);
    }
    alertstate_trim(s, now_ms);
}

// A condition that is active: its ID and its severity's rank.
struct active {
    struct buf id;
    int rank;
};

struct actives {
    struct active *items;
    size_t len, cap;
};

static void active_put(struct actives *a, struct buf id, str severity) {
    if (a->len == a->cap) {
        size_t cap = a->cap == 0 ? 16 : a->cap * 2;
        a->items = a->items == nullptr ? ALLOC(alloc_heap(), struct active, cap)
                                       : ALLOC_RESIZE(alloc_heap(), a->items, a->cap, cap);
        a->cap = cap;
    }
    a->items[a->len++] = (struct active){id, alertstate_rank(severity)};
}

static int active_order(const void *x, const void *y) {
    return str_compare(buf_str(&((const struct active *)x)->id), buf_str(&((const struct active *)y)->id));
}

// Go's activeMap: every active condition, the sources' and the listener's own (as local/<key>),
// in ID order.
static struct actives active_map(const struct alertstate_state *s) {
    struct actives a = {};
    if (s->sources.some) {
        const alertstate_source_map *sources = &s->sources.value;
        for (size_t i = 0; i < sources->len; i++) {
            const struct alertstate_source *st = &sources->items[i].value;
            for (size_t k = 0; st->issues.some && k < st->issues.value.len; k++) {
                struct buf id;
                buf_init(&id, alloc_heap());
                alertstate_id(buf_str(&sources->items[i].key), &st->issues.value.items[k], &id);
                active_put(&a, id, buf_str(&st->issues.value.items[k].severity));
            }
        }
    }
    if (s->local.some) {
        const alertstate_issue_map *local = &s->local.value;
        for (size_t i = 0; i < local->len; i++) {
            struct buf id;
            buf_init(&id, alloc_heap());
            buf_put(&id, STR("local/"));
            buf_put(&id, buf_str(&local->items[i].key));
            active_put(&a, id, buf_str(&local->items[i].value.severity));
        }
    }
    if (a.len > 1) {
        qsort(a.items, a.len, sizeof a.items[0], active_order);
    }
    return a;
}

static const struct active *active_find(const struct actives *a, str id) {
    size_t lo = 0, hi = a->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = str_compare(buf_str(&a->items[mid].id), id);
        if (c == 0) {
            return &a->items[mid];
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return nullptr;
}

static void actives_drop(struct actives *a) {
    for (size_t i = 0; i < a->len; i++) {
        buf_drop(&a->items[i].id);
    }
    if (a->items != nullptr) {
        ALLOC_DROP(alloc_heap(), a->items, a->cap);
    }
    *a = (struct actives){};
}

bool alertstate_apply_batch(struct alertstate_state *s, const struct alertstate_message *messages, size_t count,
                            str cursor, int64_t now_ms) {
    struct actives before = active_map(s);
    for (size_t i = 0; i < count; i++) {
        apply(s, &messages[i], now_ms);
    }
    if (cursor.len > 0) {
        set_text(&s->cursor, cursor);
    }
    struct actives after = active_map(s);
    bool changed = false;
    for (size_t i = 0; i < after.len; i++) {
        const struct active *old = active_find(&before, buf_str(&after.items[i].id));
        if (old == nullptr || after.items[i].rank > old->rank) {
            s->attention++;
            changed = true;
        }
    }
    actives_drop(&before);
    actives_drop(&after);
    alertstate_trim(s, now_ms);
    return changed;
}

// Puts a condition into a map of them by key, over one there; the map takes what the issue owns.
static void issue_put(alertstate_issue_map *map, str key, struct alertstate_issue i) {
    bool added;
    typeof(map->items) e = ALERTSTATE_MAP_ENTRY(*map, key, &added);
    if (!added) {
        decl_drop(&alertstate_issue_decl, &e->value);
    }
    e->value = i;
}

static const struct alertstate_issue *issue_in(const alertstate_issue_map *map, str key) {
    typeof(map->items) e = ALERTSTATE_MAP_FIND(*map, key);
    return e != nullptr ? &e->value : nullptr;
}

static struct alertstate_issue monitoring_issue(str key, str title, str detail, const char *severity, int64_t since) {
    return (struct alertstate_issue){
        .key = buf_of(key),
        .title = buf_of(title),
        .detail = buf_of(detail),
        .severity = buf_of(str_from(severity)),
        .since = since,
        .url = buf_of(STR("")),
    };
}

bool alertstate_reconcile(struct alertstate_state *s, const struct alertstate_catalog *c, bool connected,
                          int64_t down_since, str detail, int64_t now_ms) {
    alertstate_issue_map next = {};
    int64_t ms = now_ms;
    if (!connected && down_since > 0 && wrapping_sub(ms, down_since) >= (int64_t)5 * 60 * 1000) {
        struct buf cleaned;
        buf_init(&cleaned, alloc_heap());
        alertstate_text(detail, &cleaned);
        issue_put(&next, STR("connection"),
                  monitoring_issue(STR("connection"), STR("Alerts are not arriving on this PC"), buf_str(&cleaned),
                                   "critical", down_since));
        buf_drop(&cleaned);
    }
    struct buf key, title;
    buf_init(&key, alloc_heap());
    buf_init(&title, alloc_heap());
    if (connected) {
        for (size_t i = 0; c->sources.some && i < c->sources.value.len; i++) {
            const struct alertstate_source_spec *spec = &c->sources.value.items[i];
            const struct alertstate_source *st = source_of(s, buf_str(&spec->id));
            int64_t expect_by = st != nullptr ? st->expect_by : 0;
            int64_t observed = st != nullptr ? st->observed : 0;
            buf_clear(&key);
            buf_format(&key, "source/%.*s", ALERTSTATE_S(buf_str(&spec->id)));
            if (expect_by > 0 && ms > expect_by) {
                buf_clear(&title);
                buf_format(&title, "%.*s has not reported back", ALERTSTATE_S(buf_str(&spec->name)));
                issue_put(&next, buf_str(&key),
                          monitoring_issue(
                              buf_str(&key), buf_str(&title),
                              STR("It said it would report by then and has not. The last known issues are retained."),
                              "warning", expect_by));
                continue;
            }
            if (spec->max_age <= 0) {
                continue;
            }
            int64_t at = observed == 0 ? s->created : observed;
            if (wrapping_sub(ms, at) > wrapping_mul(spec->max_age, 1000)) {
                buf_clear(&title);
                buf_format(&title, "%.*s has stopped reporting", ALERTSTATE_S(buf_str(&spec->name)));
                issue_put(&next, buf_str(&key),
                          monitoring_issue(buf_str(&key), buf_str(&title),
                                           STR("Current status cannot be confirmed. The last known issues are "
                                               "retained."),
                                           "warning", wrapping_add(at, wrapping_mul(spec->max_age, 1000))));
            }
        }
    } else if (s->local.some) {
        const alertstate_issue_map *local = &s->local.value;
        for (size_t i = 0; i < local->len; i++) {
            if (str_starts_with(buf_str(&local->items[i].key), STR("source/"))) {
                struct alertstate_issue copy = {};
                alertstate_issue_copy(&local->items[i].value, &copy);
                issue_put(&next, buf_str(&local->items[i].key), copy);
            }
        }
    }
    for (size_t i = 0; i < s->problems.len; i++) {
        buf_clear(&key);
        buf_format(&key, "protocol/%.*s", ALERTSTATE_S(buf_str(&s->problems.items[i].key)));
        const struct alertstate_issue *old = s->local.some ? issue_in(&s->local.value, buf_str(&key)) : nullptr;
        issue_put(&next, buf_str(&key),
                  monitoring_issue(buf_str(&key), STR("Alert data needs attention"),
                                   buf_str(&s->problems.items[i].value), "critical",
                                   old != nullptr ? old->since : ms));
    }
    buf_drop(&key);
    buf_drop(&title);
    bool changed = false;
    alertstate_issue_map local = s->local.some ? s->local.value : (alertstate_issue_map){};
    s->local.some = false;
    s->local.value = (alertstate_issue_map){};
    for (size_t i = 0; i < local.len; i++) {
        if (issue_in(&next, buf_str(&local.items[i].key)) == nullptr) {
            struct alertstate_incident h = {.source = buf_of(STR("monitoring")), .resolved = ms};
            alertstate_issue_copy(&local.items[i].value, &h.issue);
            history_put(s, &h, true);
            decl_drop(&alertstate_incident_decl, &h);
        }
    }
    for (size_t i = 0; i < next.len; i++) {
        const struct alertstate_issue *old = issue_in(&local, buf_str(&next.items[i].key));
        if (old == nullptr ||
            alertstate_rank(buf_str(&next.items[i].value.severity)) > alertstate_rank(buf_str(&old->severity))) {
            s->attention++;
            changed = true;
        }
    }
    for (size_t i = 0; i < local.len; i++) {
        buf_drop(&local.items[i].key);
        decl_drop(&alertstate_issue_decl, &local.items[i].value);
    }
    if (local.items != nullptr) {
        ALLOC_DROP(local.a, local.items, local.cap);
    }
    s->local.some = true;
    s->local.value = next;
    alertstate_trim(s, now_ms);
    return changed;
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

// ---- The catalog

const struct alertstate_house_source alertstate_house_sources[] = {
    {"homesvc/nas", "Home services", 600},
    {"openbao/nas", "Secret store monitoring", 900},
    {"lights/hubitat", "Light monitoring", 5400},
    {"pcloud-sync/nas", "pCloud sync", 90000},
};
const size_t alertstate_house_source_count = sizeof alertstate_house_sources / sizeof alertstate_house_sources[0];

// The jobs each home PC reports as <prefix>/<pc>, by the name they show under; nullptr for
// another prefix.
static const char *pc_source(str prefix) {
    if (str_eq(prefix, STR("home-sync"))) {
        return "Home sync";
    }
    if (str_eq(prefix, STR("event-logs"))) {
        return "Event logs";
    }
    if (str_eq(prefix, STR("alerts"))) {
        return "Alerts";
    }
    return nullptr;
}

static void spec_push(struct alertstate_catalog *c, str id, str name, int64_t max_age) {
    struct alertstate_source_spec *spec = DECL_PUSH(c->sources.value, alloc_heap());
    spec->id = buf_of(id);
    spec->name = buf_of(name);
    spec->max_age = max_age;
}

void alertstate_house_catalog(const struct alertstate_state *seen, struct alertstate_catalog *c) {
    *c = (struct alertstate_catalog){};
    c->sources.some = true;
    for (size_t i = 0; i < alertstate_house_source_count; i++) {
        spec_push(c, str_from(alertstate_house_sources[i].id), str_from(alertstate_house_sources[i].name),
                  alertstate_house_sources[i].max_age);
    }
    if (seen == nullptr || !seen->sources.some) {
        return;
    }
    // The map is in key order, so the PC sources come in ID order.
    struct buf name;
    buf_init(&name, alloc_heap());
    for (size_t i = 0; i < seen->sources.value.len; i++) {
        str id = buf_str(&seen->sources.value.items[i].key);
        size_t slash = str_find(id, STR("/"));
        if (slash == id.len) {
            continue;
        }
        str prefix = str_slice(id, 0, slash);
        str pc = str_slice(id, slash + 1, id.len - slash - 1);
        const char *shown = pc_source(prefix);
        if (shown == nullptr || pc.len == 0 || str_find(pc, STR("/")) != pc.len) {
            continue;
        }
        buf_clear(&name);
        buf_format(&name, "%s \xC2\xB7 %.*s", shown, ALERTSTATE_S(pc));
        spec_push(c, id, buf_str(&name), 0);
    }
    buf_drop(&name);
}

enum status alertstate_parse_catalog(str b, struct alertstate_catalog *c, struct error *err) {
    *c = (struct alertstate_catalog){};
    if (decl_json_read(&alertstate_catalog_decl, b, c, alloc_heap(), err) != status_ok) {
        *c = (struct alertstate_catalog){};
        return status_failed;
    }
    const char *why = nullptr;
    if (!c->sources.some || c->sources.value.len == 0) {
        why = "no alert sources are configured";
    }
    for (size_t i = 0; why == nullptr && i < c->sources.value.len; i++) {
        const struct alertstate_source_spec *s = &c->sources.value.items[i];
        bool repeated = false;
        for (size_t k = 0; k < i && !repeated; k++) {
            repeated = str_eq(buf_str(&c->sources.value.items[k].id), buf_str(&s->id));
        }
        if (s->id.len == 0 || s->name.len == 0 || s->max_age < 0 || repeated) {
            why = "invalid alert source configuration";
        }
    }
    if (why != nullptr) {
        decl_drop(&alertstate_catalog_decl, c);
        *c = (struct alertstate_catalog){};
        error_set(err, "%s", why);
        return status_failed;
    }
    return status_ok;
}

// ---- The listener's names

// Go's objectName: the socket's path with \, / and : made _.
static void object_name(str socket, struct buf *out) {
    for (size_t i = 0; i < socket.len; i++) {
        char b = socket.ptr[i];
        buf_put_byte(out, b == '\\' || b == '/' || b == ':' ? '_' : b);
    }
}

void alertstate_listener_lock(str socket, struct buf *out) {
    buf_put(out, STR("Local\\at-alerts-"));
    object_name(socket, out);
}

void alertstate_listener_stop(str socket, struct buf *out) {
    buf_put(out, STR("Local\\at-alerts-stop-"));
    object_name(socket, out);
}
