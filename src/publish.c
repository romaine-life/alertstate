// The producer's side (Go's publish.go): alertstate_publish keeps a source's current conditions in
// its file, then puts the complete current state, with the occurrences that closed, where its caller
// says (ix's feed: the house's records). A recovered condition that could not be put while active
// goes only into history; it is never put as current.
#include <string.h>

#include "internal.h"
#include "platform/core.h"
#include "platform/file.h"

static void own_text(struct buf *b, str text) {
    buf_init(b, alloc_heap());
    buf_put(b, text);
}

// The publisher's lock: its folder made, then <file>.lock made and locked exclusively, so two
// publishers of one source wait for each other.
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

// Whether p has a file beside get: its pending is some, if only of none, while what it holds is still to be put.
static bool has_both(const struct alertstate_publisher *p) {
    return p->get != nullptr && p->file.len > 0;
}

// What the file holds that never came to where get reads: the occurrences that closed, and what was current.
static void take_held(const struct alertstate_publisher *p, struct alertstate_published *old) {
    struct alertstate_published held;
    struct error unread; // a file that can't be read holds nothing that can be put
    if (read_published(p->file, &held, &unread) != status_ok) {
        return;
    }
    old->revision = held.revision;
    // One that closed meanwhile is over there too, before what came after it: the same key may be current again.
    size_t there = 0;
    for (size_t i = 0; i < old->current.value.len; i++) {
        struct alertstate_issue *c = &old->current.value.items[i];
        bool over = false;
        for (size_t k = 0; held.pending.some && k < held.pending.value.len && !over; k++) {
            const struct alertstate_issue *h = &held.pending.value.items[k].issue;
            over = h->since == c->since && str_eq(buf_str(&h->key), buf_str(&c->key));
        }
        if (over) {
            decl_drop(&alertstate_issue_decl, c);
        } else {
            old->current.value.items[there++] = *c;
        }
    }
    old->current.value.len = there;
    for (size_t i = 0; held.pending.some && held.current.some && i < held.current.value.len; i++) {
        const struct alertstate_issue *c = &held.current.value.items[i];
        bool has = false;
        for (size_t k = 0; k < there && !has; k++) {
            has = str_eq(buf_str(&old->current.value.items[k].key), buf_str(&c->key));
        }
        if (!has) {
            alertstate_issue_copy(c, DECL_PUSH(old->current.value, alloc_heap()));
        }
    }
    old->pending = held.pending;
    held.pending = (typeof(held.pending)){};
    decl_drop(&alertstate_published_decl, &held);
}

// The state before this publish: get's, where the put puts, or the file's; with both, get's and what the file holds for
// it, or the file's alone while get doesn't answer. count: how many are current now.
STATUS static enum status read_before(const struct alertstate_publisher *p, size_t count, struct alertstate_published *old,
                                      struct error *err) {
    if (p->get == nullptr) {
        return read_published(p->file, old, err);
    }
    *old = (struct alertstate_published){.current = {.some = true}};
    if (p->get(p->get_ctx, p->source, old, err) != status_ok) {
        decl_drop(&alertstate_published_decl, old);
        *old = (struct alertstate_published){};
        struct error unread;
        if (has_both(p) && platform_file_exists(p->file) && read_published(p->file, old, &unread) == status_ok) {
            return status_ok;
        }
        // Neither says what is current: one that began is told all the same, and that none is any more can't be, as what
        // would close isn't known.
        *old = (struct alertstate_published){};
        return has_both(p) && count > 0 ? status_ok : status_failed;
    }
    old->current.some = true;
    if (has_both(p)) {
        take_held(p, old);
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

// Keeps the state, then puts the snapshot and the closed occurrences.
STATUS static enum status publish_locked(const struct alertstate_publisher *p, const struct alertstate_issue *issues,
                                         size_t count, struct error *err) {
    struct alertstate_published old;
    if (read_before(p, count, &old, err) != status_ok) {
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
    state.pending.some = state.pending.some || has_both(p);
    if (state.pending.some) {
        trim_pending(&state.pending.value, ms - (int64_t)ALERTSTATE_KEEP_DAYS * 24 * 60 * 60 * 1000);
    }
    // The snapshot, checked as a message before it is kept: it borrows the state's current issues, so it is never
    // dropped.
    struct alertstate_message m = {
        .revision = state.revision,
        .observed = ms,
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
    buf_drop(&m.schema);
    buf_drop(&m.kind);
    buf_drop(&m.source);
    if (s == status_ok) {
        decl_drop(&alertstate_message_decl, &checked);
        s = p->file.len == 0 ? status_ok : alertstate_save(p->file, &alertstate_published_decl, &state, err);
        // A full disk doesn't keep it from being told: the next reads it back from there.
        s = has_both(p) ? status_ok : s;
    }
    size_t closed = state.pending.some ? state.pending.value.len : 0;
    if (s == status_ok) {
        s = p->put(p->put_ctx, p->source, current->items, current->len, state.pending.value.items, closed, err);
    }
    if (s == status_ok && closed > 0 && p->get == nullptr) {
        drop_front(&state.pending.value, closed);
        s = alertstate_save(p->file, &alertstate_published_decl, &state, err);
    }
    if (s == status_ok && has_both(p)) {
        const struct alertstate_published in = {.revision = state.revision, .current = state.current}; // borrowed
        struct error unkept;
        if (alertstate_save(p->file, &alertstate_published_decl, &in, &unkept) != status_ok) {
            // A full disk: none is better than one that says it still has to be put, and get has it all.
            (void)platform_file_remove(p->file, &unkept);
        }
    }
    decl_drop(&alertstate_published_decl, &state);
    return s;
}

enum status alertstate_publish(const struct alertstate_publisher *p, const struct alertstate_issue *issues,
                               size_t count, struct error *err) {
    if (p->file.len == 0) {
        return publish_locked(p, issues, count, err); // no file: where it is put is its one state
    }
    struct platform_file lock;
    if (lock_file(p->file, &lock, err) != status_ok) {
        // No room for the lock's file either: told all the same.
        return has_both(p) && platform_error_is_full(err) ? publish_locked(p, issues, count, err) : status_failed;
    }
    enum status s = publish_locked(p, issues, count, err);
    unlock_file(&lock);
    return s;
}
