// The state files (Go's storage.go): the listener's state read and replaced, and the catalog read.
// platform opens every file shared for deleting and renames with POSIX semantics (ORD-230), so the
// listener can replace current.json while a viewer has it open; a plain read and rename can't, and
// the listener's rename failed with "Access is denied" and stopped it (AHT-219). A file's failure
// is worded as platform words it.
#include <stdio.h>

#include "internal.h"
#include "platform/core.h"
#include "platform/file.h"

// Whether a failed read was of a file that isn't there.
static bool missing(str path) {
    return !platform_file_exists(path);
}

// The saved source as the snapshot message it came from: it borrows the source's strings and
// issues, so it is never dropped.
static struct alertstate_message saved_snapshot(const struct buf *schema, const struct buf *kind, const struct buf *id,
                                                const struct alertstate_source *st) {
    struct alertstate_message m = {
        .schema = *schema,
        .kind = *kind,
        .source = *id,
        .revision = st->revision,
        .observed = st->observed,
        .issues = {.some = st->issues.some},
    };
    ALERTSTATE_LIST_BORROW(m.issues.value, st->issues.value);
    return m;
}

// Whether the message, written as Go writes it, decodes; why not is said in err.
STATUS static enum status redecodes(const struct alertstate_message *m, struct error *err) {
    struct buf b;
    buf_init(&b, alloc_heap());
    alertstate_message_json(m, &b);
    struct alertstate_message back;
    enum status s = alertstate_decode(buf_str(&b), &back, err);
    if (s == status_ok) {
        decl_drop(&alertstate_message_decl, &back);
    }
    buf_drop(&b);
    return s;
}

// Every saved source and incident, checked as a message: the first by key that isn't valid is
// named in err.
STATUS static enum status check_saved(const struct alertstate_state *s, struct error *err) {
    struct buf schema, snapshot, resolved, id;
    buf_init(&schema, alloc_heap());
    buf_init(&snapshot, alloc_heap());
    buf_init(&resolved, alloc_heap());
    buf_init(&id, alloc_heap());
    buf_put(&schema, STR(ALERTSTATE_SCHEMA));
    buf_put(&snapshot, STR("snapshot"));
    buf_put(&resolved, STR("resolved"));
    enum status result = status_ok;
    const alertstate_source_map *sources = &s->sources.value;
    for (size_t i = 0; result == status_ok && i < sources->len; i++) {
        struct alertstate_message m = saved_snapshot(&schema, &snapshot, &sources->items[i].key, &sources->items[i].value);
        struct error why;
        if (redecodes(&m, &why) != status_ok) {
            error_set(err, "invalid saved source %.*s: %s", ALERTSTATE_S(buf_str(&sources->items[i].key)), why.text);
            result = status_failed;
        }
    }
    const alertstate_history_map *history = &s->history.value;
    for (size_t i = 0; result == status_ok && i < history->len; i++) {
        const struct alertstate_incident *h = &history->items[i].value;
        struct alertstate_message m = {
            .schema = schema,
            .kind = resolved,
            .source = h->source,
            .revision = 1,
            .observed = h->resolved,
            .incident = {.some = true, .value = *h},
        };
        struct error why;
        buf_clear(&id);
        alertstate_incident_id(h, &id);
        if (redecodes(&m, &why) != status_ok || !str_eq(buf_str(&id), buf_str(&history->items[i].key))) {
            error_set(err, "invalid saved incident %.*s", ALERTSTATE_S(buf_str(&history->items[i].key)));
            result = status_failed;
        }
    }
    buf_drop(&schema);
    buf_drop(&snapshot);
    buf_drop(&resolved);
    buf_drop(&id);
    return result;
}

enum status alertstate_read(str path, int64_t now_ms, struct alertstate_state *s, struct error *err) {
    *s = (struct alertstate_state){};
    struct buf text;
    buf_init(&text, alloc_heap());
    if (platform_file_read(path, &text, err) != status_ok) {
        buf_drop(&text);
        if (missing(path)) {
            alertstate_new_state(now_ms, s);
            return status_ok;
        }
        return status_failed;
    }
    struct error why;
    enum status got = decl_json_read(&alertstate_state_decl, buf_str(&text), s, alloc_heap(), &why);
    buf_drop(&text);
    if (got != status_ok) {
        *s = (struct alertstate_state){};
        error_set(err, "read current alert state: %s", why.text);
        return status_failed;
    }
    enum status result = status_ok;
    if (s->version != 1 || !s->sources.some || !s->history.some || !s->local.some || s->cursor.len == 0) {
        error_set(err, "invalid current alert state file");
        result = status_failed;
    } else {
        result = check_saved(s, err);
    }
    if (result != status_ok) {
        decl_drop(&alertstate_state_decl, s);
        *s = (struct alertstate_state){};
        return status_failed;
    }
    alertstate_trim(s, now_ms);
    return status_ok;
}

enum status alertstate_save(str path, const struct decl_type *type, const void *v, struct error *err) {
    struct buf b;
    buf_init(&b, alloc_heap());
    alertstate_marshal(type, v, &b);
    enum status s = alertstate_atomic(path, buf_str(&b), err);
    buf_drop(&b);
    return s;
}

enum status alertstate_atomic(str path, str b, struct error *err) {
    // Go's filepath.Dir: "." for a bare name.
    str dir = platform_path_parent(path);
    if (dir.len == 0) {
        dir = STR(".");
    }
    if (platform_dir_create_all(dir, err) != status_ok) {
        return status_failed;
    }
    struct buf name;
    buf_init(&name, alloc_heap());
    struct platform_file f = {-1};
    // Go's os.CreateTemp(dir, ".alert-state-*"): a random name, tried again while it is taken.
    for (int tries = 0;; tries++) {
        uint32_t n;
        if (platform_random(&n, sizeof n, err) != status_ok) {
            buf_drop(&name);
            return status_failed;
        }
        char leaf[32];
        int len = snprintf(leaf, sizeof leaf, ".alert-state-%u", (unsigned)n);
        buf_clear(&name);
        platform_path_join(&name, dir, (str){leaf, (size_t)len});
        if (platform_file_open(buf_str(&name), platform_open_new, &f, err) == status_ok) {
            break;
        }
        if (tries == 10'000 || !platform_file_exists(buf_str(&name))) {
            buf_drop(&name);
            return status_failed;
        }
    }
    enum status s = platform_file_write_all(f, b, err);
    if (s == status_ok) {
        s = platform_file_sync(f, err);
    }
    // Closed before the rename, as the Go closes it.
    platform_file_close(&f);
    if (s == status_ok) {
        s = platform_file_rename(buf_str(&name), path, err);
    }
    struct error ignored;
    if (s != status_ok && platform_file_remove(buf_str(&name), &ignored) != status_ok) {
        // A temporary file left behind is only litter, as the Go's ignored os.Remove leaves it.
    }
    buf_drop(&name);
    return s;
}

enum status alertstate_read_catalog(str path, struct alertstate_catalog *c, struct error *err) {
    *c = (struct alertstate_catalog){};
    struct buf text;
    buf_init(&text, alloc_heap());
    struct error why;
    if (platform_file_read(path, &text, &why) != status_ok) {
        buf_drop(&text);
        error_set(err, "alert source configuration: %s", why.text);
        return status_failed;
    }
    enum status s = alertstate_parse_catalog(buf_str(&text), c, err);
    buf_drop(&text);
    return s;
}
