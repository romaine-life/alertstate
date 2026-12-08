// The producer's side (Go's publish.go): alertstate_publish keeps a source's current conditions in
// its file, then sends the latest complete snapshot, then the occurrences that closed. A recovered
// condition that could not be sent while active goes only into history; it is never replayed as
// current.
#include <string.h>

#include "internal.h"
#include "platform/core.h"
#include "platform/file.h"

// The most closed occurrences one publish sends.
#define SEND_LIMIT 10

// The most of an answer's body read, then dropped.
static constexpr uint64_t answer_limit = (uint64_t)1024 * 1024;

static void own_text(struct buf *b, str text) {
    buf_init(b, alloc_heap());
    buf_put(b, text);
}

// The publisher's lock: its folder made, then <file>.lock made and locked exclusively, the Go's
// lock, so a Go and a C publisher of one source wait for each other.
STATUS static enum status lock_file(str file, struct platform_file *lock, struct error *err) {
    struct buf path;
    buf_init(&path, alloc_heap());
    buf_put(&path, file);
    buf_put(&path, STR(".lock"));
    str dir = platform_path_parent(buf_str(&path));
    enum status s = dir.len == 0 ? status_ok : platform_dir_create_all(dir, err);
    if (s == status_ok) {
        s = platform_file_open(buf_str(&path), platform_open_write, lock, err);
    }
    buf_drop(&path);
    if (s != status_ok) {
        return status_failed;
    }
    if (platform_file_lock(*lock, err) != status_ok) {
        platform_file_close(lock);
        return status_failed;
    }
    return status_ok;
}

static void unlock_file(struct platform_file *lock) {
    platform_file_unlock(*lock);
    platform_file_close(lock);
}

// What the publisher's file holds: none there is a new publisher's.
STATUS static enum status read_published(str file, struct alertstate_published *old, struct error *err) {
    *old = (struct alertstate_published){};
    struct buf text;
    buf_init(&text, alloc_heap());
    if (platform_file_read(file, &text, err) != status_ok) {
        buf_drop(&text);
        return platform_file_exists(file) ? status_failed : status_ok;
    }
    enum status s = decl_json_read(&alertstate_published_decl, buf_str(&text), old, alloc_heap(), err);
    buf_drop(&text);
    if (s != status_ok) {
        *old = (struct alertstate_published){};
        return status_failed;
    }
    if (old->revision < 1 || !old->current.some) {
        decl_drop(&alertstate_published_decl, old);
        *old = (struct alertstate_published){};
        error_set(err, "invalid persisted producer state");
        return status_failed;
    }
    return status_ok;
}

static int64_t system_now(void) {
    return platform_unix_ns() / 1'000'000;
}

// The issues as the source's current state: each cleaned, keeping the start a condition of the
// same key had before, or starting now.
static void current_of(const struct alertstate_issue *issues, size_t count, const struct alertstate_issue *before,
                       size_t before_len, int64_t ms, alertstate_current_list *out) {
    *out = (alertstate_current_list){};
    for (size_t i = 0; i < count; i++) {
        struct alertstate_issue *c = DECL_PUSH(*out, alloc_heap());
        alertstate_issue_copy(&issues[i], c);
        alertstate_issue_clean(c);
        for (size_t k = 0; c->since == 0 && k < before_len; k++) {
            if (str_eq(buf_str(&before[k].key), buf_str(&c->key))) {
                c->since = before[k].since;
            }
        }
        if (c->since == 0) {
            c->since = ms;
        }
    }
}

// Removes the first n incidents.
static void drop_front(alertstate_incident_list *list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        decl_drop(&alertstate_incident_decl, &list->items[i]);
    }
    memmove(&list->items[0], &list->items[n], (list->len - n) * sizeof list->items[0]);
    list->len -= n;
}

// The incidents resolved at cutoff or later, at most the newest ALERTSTATE_MAX_HISTORY.
static void trim_pending(alertstate_incident_list *pending, int64_t cutoff) {
    size_t kept = 0;
    for (size_t i = 0; i < pending->len; i++) {
        if (pending->items[i].resolved >= cutoff) {
            pending->items[kept++] = pending->items[i];
        } else {
            decl_drop(&alertstate_incident_decl, &pending->items[i]);
        }
    }
    pending->len = kept;
    if (pending->len > ALERTSTATE_MAX_HISTORY) {
        drop_front(pending, pending->len - ALERTSTATE_MAX_HISTORY);
    }
}

// Up to limit bytes of an answer's body, read and dropped; a failure to read is said in why.
STATUS static enum status drain(struct netclient_response *r, uint64_t limit, struct netclient_error *why) {
    char chunk[16384];
    uint64_t left = limit;
    while (left > 0) {
        size_t got = 0;
        size_t want = left < sizeof chunk ? (size_t)left : sizeof chunk;
        if (netclient_response_read(r, chunk, want, &got, why) != status_ok) {
            return status_failed;
        }
        if (got == 0) {
            break;
        }
        left -= got;
    }
    return status_ok;
}

// Where and how the messages go.
struct sender {
    struct netclient_client *client;
    struct netclient_cancel *cancel;
    struct buf url;
    struct buf auth;
};

// Sends one message: the body ntfy's publish takes is Go's map[string]any, so its keys sorted.
STATUS static enum status post(const struct sender *to, const struct alertstate_message *m, struct error *err) {
    struct buf message, serde, body;
    buf_init(&message, alloc_heap());
    alertstate_message_json(m, &message);
    if (message.len > ALERTSTATE_MAX_MESSAGE) {
        buf_drop(&message);
        error_set(err, "current alert snapshot is too large");
        return status_failed;
    }
    buf_init(&serde, alloc_heap());
    buf_init(&body, alloc_heap());
    struct decl_json_writer w;
    decl_json_writer_init(&w, &serde, decl_json_compact);
    decl_json_object_begin(&w);
    decl_json_key(&w, STR("message"));
    decl_json_string(&w, buf_str(&message));
    decl_json_key(&w, STR("priority"));
    decl_json_i64(&w, 1);
    decl_json_key(&w, STR("title"));
    decl_json_string(&w, STR("Current alert state"));
    decl_json_key(&w, STR("topic"));
    decl_json_string(&w, STR("alert-state"));
    decl_json_object_end(&w);
    alertstate_go_json(buf_str(&serde), &body);
    buf_drop(&message);
    buf_drop(&serde);
    struct netclient_header headers[] = {
        {STR("Authorization"), buf_str(&to->auth)},
        {STR("Content-Type"), STR("application/json")},
    };
    struct netclient_request req = {
        .method = STR("POST"),
        .url = buf_str(&to->url),
        .headers = headers,
        .header_count = 2,
        .has_body = true,
        .body = buf_str(&body),
        // A repeat after a lost answer is dropped by its revision (a snapshot) or its incident ID (a
        // resolved one), so it is safe to resend.
        .replay = netclient_replay_idempotent,
        .cancel = to->cancel,
    };
    struct netclient_response *resp = nullptr;
    struct netclient_error failed;
    enum status sent = netclient_send(to->client, &req, &resp, &failed);
    buf_drop(&body);
    if (sent != status_ok) {
        error_set(err, "%.*s", ALERTSTATE_S(netclient_error_text(&failed)));
        return status_failed;
    }
    struct netclient_error read_failed;
    enum status read = drain(resp, answer_limit, &read_failed);
    uint16_t status = netclient_response_status(resp);
    if (status / 100 != 2) {
        error_set(err, "alert-state delivery answered %.*s", ALERTSTATE_S(netclient_response_status_line(resp)));
        netclient_response_free(resp);
        return status_failed;
    }
    netclient_response_free(resp);
    if (read != status_ok) {
        error_set(err, "%.*s", ALERTSTATE_S(netclient_error_text(&read_failed)));
        return status_failed;
    }
    return status_ok;
}

// The sign-in and the address the messages go to, after the token file is read.
STATUS static enum status sender_of(const struct alertstate_publisher *p, struct netclient_cancel *cancel,
                                    struct sender *to, struct error *err) {
    struct buf file;
    buf_init(&file, alloc_heap());
    if (platform_file_read(p->token_file, &file, err) != status_ok) {
        buf_drop(&file);
        return status_failed;
    }
    str token = alertstate_trim_space(buf_str(&file));
    if (token.len == 0) {
        buf_drop(&file);
        error_set(err, "alert-state credential is missing");
        return status_failed;
    }
    *to = (struct sender){.client = p->client != nullptr ? p->client : netclient_shared(), .cancel = cancel};
    buf_init(&to->auth, alloc_heap());
    buf_put(&to->auth, STR("Bearer "));
    // A token byte that isn't UTF-8 goes as the byte, as Go sends it.
    buf_put(&to->auth, token);
    memset(file.ptr, 0, file.len);
    buf_drop(&file);
    str base = p->url;
    while (base.len > 0 && base.ptr[base.len - 1] == '/') {
        base.len--;
    }
    buf_init(&to->url, alloc_heap());
    buf_put(&to->url, base);
    buf_put_byte(&to->url, '/');
    return status_ok;
}

static void sender_drop(struct sender *to) {
    memset(to->auth.ptr, 0, to->auth.len);
    buf_drop(&to->auth);
    buf_drop(&to->url);
}

// Keeps the state, then sends the snapshot and the closed occurrences.
STATUS static enum status publish_locked(const struct alertstate_publisher *p, struct netclient_cancel *cancel,
                                         const struct alertstate_issue *issues, size_t count, struct error *err) {
    struct alertstate_published old;
    if (read_published(p->file, &old, err) != status_ok) {
        return status_failed;
    }
    int64_t ms = p->now != nullptr ? p->now(p->now_ctx) : system_now();
    const struct alertstate_issue *old_current = old.current.value.items;
    size_t old_len = old.current.some ? old.current.value.len : 0;
    struct alertstate_published state = {
        .revision = ms > (int64_t)((uint64_t)old.revision + 1) ? ms : (int64_t)((uint64_t)old.revision + 1),
        .current = {.some = true},
        .pending = old.pending,
    };
    old.pending = (typeof(old.pending)){};
    current_of(issues, count, old_current, old_len, ms, &state.current.value);
    const alertstate_current_list *current = &state.current.value;
    for (size_t i = 0; i < old_len; i++) {
        const struct alertstate_issue *before = &old_current[i];
        bool kept = false;
        for (size_t k = 0; k < current->len && !kept; k++) {
            kept = str_eq(buf_str(&current->items[k].key), buf_str(&before->key)) &&
                   current->items[k].since == before->since;
        }
        if (!kept) {
            state.pending.some = true;
            struct alertstate_incident *h = DECL_PUSH(state.pending.value, alloc_heap());
            own_text(&h->source, p->source);
            alertstate_issue_copy(before, &h->issue);
            h->resolved = ms;
        }
    }
    decl_drop(&alertstate_published_decl, &old);
    if (state.pending.some) {
        trim_pending(&state.pending.value, ms - (int64_t)ALERTSTATE_KEEP_DAYS * 24 * 60 * 60 * 1000);
    }
    // The snapshot borrows the state's current issues, so it is never dropped.
    struct alertstate_message m = {
        .revision = state.revision,
        .observed = ms,
        .expect_by = p->expect_by,
        .issues = {.some = true},
    };
    ALERTSTATE_LIST_BORROW(m.issues.value, state.current.value);
    own_text(&m.schema, STR(ALERTSTATE_SCHEMA));
    own_text(&m.kind, STR("snapshot"));
    own_text(&m.source, p->source);
    struct buf wire;
    buf_init(&wire, alloc_heap());
    alertstate_message_json(&m, &wire);
    struct alertstate_message checked;
    enum status s = alertstate_decode(buf_str(&wire), &checked, err);
    buf_drop(&wire);
    if (s == status_ok) {
        decl_drop(&alertstate_message_decl, &checked);
        s = alertstate_save(p->file, &alertstate_published_decl, &state, err);
    }
    struct sender to = {};
    bool signed_in = false;
    if (s == status_ok) {
        s = sender_of(p, cancel, &to, err);
        signed_in = s == status_ok;
    }
    if (s == status_ok) {
        s = post(&to, &m, err);
    }
    for (size_t n = 0; s == status_ok && n < SEND_LIMIT && state.pending.some && state.pending.value.len > 0; n++) {
        // The resolved message borrows the first pending incident.
        struct alertstate_message h = {
            .schema = m.schema,
            .kind = {},
            .source = m.source,
            .revision = state.revision,
            .observed = ms,
            .incident = {.some = true, .value = state.pending.value.items[0]},
        };
        own_text(&h.kind, STR("resolved"));
        s = post(&to, &h, err);
        buf_drop(&h.kind);
        if (s == status_ok) {
            drop_front(&state.pending.value, 1);
            s = alertstate_save(p->file, &alertstate_published_decl, &state, err);
        }
    }
    if (signed_in) {
        sender_drop(&to);
    }
    buf_drop(&m.schema);
    buf_drop(&m.kind);
    buf_drop(&m.source);
    decl_drop(&alertstate_published_decl, &state);
    return s;
}

enum status alertstate_publish(const struct alertstate_publisher *p, struct netclient_cancel *cancel,
                               const struct alertstate_issue *issues, size_t count, struct error *err) {
    struct platform_file lock;
    if (lock_file(p->file, &lock, err) != status_ok) {
        return status_failed;
    }
    enum status s = publish_locked(p, cancel, issues, count, err);
    unlock_file(&lock);
    return s;
}
