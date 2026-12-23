// The Rust's tests (rust/src/tests.rs and tests_publish.rs: the Go package's contracts_test.go and
// storage_windows_test.go carried over), the publisher's against a put of the test's own, and tests
// of what the Rust left to its comparisons with the Go: the refusals' words, the state file read
// back, history's trim and the IDs.
#include "alertstate.h"

#include <test_harness.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "../src/internal.h"
#include "platform/core.h"
#include "platform/file.h"

// ---- Helpers

static constexpr int64_t minute_ms = 60'000;

static struct buf text_of(const char *text) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, str_from(text));
    return b;
}

static int64_t now_ms(void) {
    return platform_unix_ns() / 1'000'000;
}

static struct alertstate_issue issue(const char *key, const char *title, const char *severity, int64_t since) {
    return (struct alertstate_issue){
        .key = text_of(key),
        .title = text_of(title),
        .detail = text_of(""),
        .severity = text_of(severity),
        .since = since,
        .url = text_of(""),
    };
}

// A snapshot from source at revision rev (observed then too) of copies of the issues.
static struct alertstate_message snapshot_of(const char *source, int64_t rev, const struct alertstate_issue *issues,
                                             size_t count) {
    struct alertstate_message m = {
        .schema = text_of(ALERTSTATE_SCHEMA),
        .kind = text_of("snapshot"),
        .source = text_of(source),
        .revision = rev,
        .observed = rev,
        .issues = {.some = true},
    };
    for (size_t i = 0; i < count; i++) {
        alertstate_issue_copy(&issues[i], DECL_PUSH(m.issues.value, alloc_heap()));
    }
    return m;
}

// A folder of its own under the temporary folder, as tempfile's tempdir.
static void temp_dir(struct buf *dir) {
    static int made;
    buf_init(dir, alloc_heap());
    struct buf base;
    buf_init(&base, alloc_heap());
    platform_temp_dir(&base);
    uint32_t n = 0;
    struct error err;
    if (platform_random(&n, sizeof n, &err) != status_ok) {
        fault("%s", err.text);
    }
    char leaf[64];
    int len =
        snprintf(leaf, sizeof leaf, "alertstate-test-%" PRIu32 "-%d-%08" PRIx32, platform_process_id(), ++made, n);
    platform_path_join(dir, buf_str(&base), (str){leaf, (size_t)len});
    buf_drop(&base);
    if (platform_dir_create_all(buf_str(dir), &err) != status_ok) {
        fault("%s", err.text);
    }
}

// Removes the folder and the files in it.
static void temp_dir_remove(struct buf *dir) {
    struct platform_buf_list names;
    platform_buf_list_init(&names, alloc_heap());
    struct error err;
    if (platform_dir_list(buf_str(dir), &names, &err) != status_ok) {
        fault("%s", err.text);
    }
    for (size_t i = 0; i < names.len; i++) {
        struct buf path;
        buf_init(&path, alloc_heap());
        platform_path_join(&path, buf_str(dir), buf_str(&names.items[i]));
        if (platform_file_remove(buf_str(&path), &err) != status_ok) {
            fault("%s", err.text);
        }
        buf_drop(&path);
    }
    platform_buf_list_drop(&names);
    if (platform_dir_remove(buf_str(dir), &err) != status_ok) {
        fault("%s", err.text);
    }
    buf_drop(dir);
}

// name in dir.
static struct buf path_in(const struct buf *dir, const char *name) {
    struct buf path;
    buf_init(&path, alloc_heap());
    platform_path_join(&path, buf_str(dir), str_from(name));
    return path;
}

// ---- The messages (contracts_test.go)

TEST(a_message_without_expect_by_decodes) {
    struct alertstate_message m = snapshot_of("a", 1, nullptr, 0);
    struct buf b;
    buf_init(&b, alloc_heap());
    alertstate_message_json(&m, &b);
    EXPECT(str_find(buf_str(&b), STR("expectBy")) == b.len); // written when unset
    EXPECT_STR_EQ(buf_str(&b), STR("{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"a\","
                                   "\"revision\":1,\"observed\":1,\"issues\":[]}"));
    struct alertstate_message back;
    struct error err;
    CHECK_EQ(alertstate_decode(buf_str(&b), &back, &err), status_ok);
    decl_drop(&alertstate_message_decl, &back);
    decl_drop(&alertstate_message_decl, &m);
    buf_drop(&b);
}

// ---- What the Rust left to its comparisons with the Go

TEST(decode_words_its_refusals_as_go_does) {
    struct {
        const char *json, *why;
    } cases[] = {
        {"{\"schema\":\"at.alerts/v2\",\"kind\":\"snapshot\",\"source\":\"a\",\"revision\":1,\"observed\":1,"
         "\"issues\":[]}",
         "alert source sent an invalid state envelope"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\" a\",\"revision\":1,\"observed\":1,"
         "\"issues\":[]}",
         "alert source sent an invalid state envelope"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"a\",\"revision\":0,\"observed\":1,"
         "\"issues\":[]}",
         "alert source sent an invalid state envelope"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"a\",\"revision\":1,\"observed\":1,"
         "\"issues\":[{\"key\":\"k\",\"title\":\"t\",\"since\":1},{\"key\":\" k \",\"title\":\"u\",\"since\":2}]}",
         "invalid or duplicate condition key"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"a\",\"revision\":1,\"observed\":1,"
         "\"issues\":[{\"key\":\"k\",\"title\":\"t\",\"since\":1,\"severity\":\"info\"}]}",
         "invalid or duplicate condition key"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"resolved\",\"source\":\"a\",\"revision\":1,\"observed\":1}",
         "invalid resolved incident"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"resolved\",\"source\":\"a\",\"revision\":1,\"observed\":1,"
         "\"incident\":{\"source\":\"b\",\"issue\":{\"key\":\"k\",\"title\":\"t\",\"since\":1},\"resolved\":2}}",
         "invalid resolved incident"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"resolved\",\"source\":\"a\",\"revision\":1,\"observed\":1,"
         "\"incident\":{\"source\":\"a\",\"issue\":{\"key\":\"k\",\"title\":\"t\",\"since\":3},\"resolved\":2}}",
         "invalid incident times"},
        {"{\"schema\":\"at.alerts/v1\",\"kind\":\"gone\\n\\u00e9\",\"source\":\"a\",\"revision\":1,\"observed\":1}",
         "unknown alert state kind \"gone\\n\xC3\xA9\""},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct alertstate_message m;
        struct error err;
        EXPECT_EQ(alertstate_decode(str_from(cases[i].json), &m, &err), status_failed);
        EXPECT_STR_EQ(str_from(err.text), str_from(cases[i].why));
    }
    // Over the limit.
    struct buf big;
    buf_init(&big, alloc_heap());
    for (size_t i = 0; i <= ALERTSTATE_MAX_MESSAGE; i++) {
        buf_put_byte(&big, ' ');
    }
    struct alertstate_message m;
    struct error err;
    EXPECT_EQ(alertstate_decode(buf_str(&big), &m, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("alert state exceeds 262144 bytes"));
    buf_drop(&big);
    // A valid one is cleaned: its severity defaulted, its text's runs of space one space.
    const char *ok = "{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"a\",\"revision\":1,"
                     "\"observed\":1,\"issues\":[{\"key\":\" k\\u0007 x \",\"title\":\"t\\n\\tu\",\"since\":1}]}";
    CHECK_EQ(alertstate_decode(str_from(ok), &m, &err), status_ok);
    EXPECT_STR_EQ(buf_str(&m.issues.value.items[0].key), STR("k x"));
    EXPECT_STR_EQ(buf_str(&m.issues.value.items[0].title), STR("t u"));
    EXPECT_STR_EQ(buf_str(&m.issues.value.items[0].severity), STR("warning"));
    decl_drop(&alertstate_message_decl, &m);
}

TEST(an_id_is_half_the_sha256_of_source_key_and_start) {
    struct alertstate_issue i = issue("x", "Down", "warning", 1);
    struct buf id;
    buf_init(&id, alloc_heap());
    alertstate_id(STR("test"), &i, &id);
    EXPECT_STR_EQ(buf_str(&id), STR("1ead19cccdd02d49685c2467d057f1d6"));
    buf_drop(&id);
    decl_drop(&alertstate_issue_decl, &i);
}

TEST(text_and_rank_as_go_has_them) {
    struct buf out;
    buf_init(&out, alloc_heap());
    alertstate_text(STR("\t a\x01\x7f b \xE2\x80\x83 c\xff "), &out);
    EXPECT_STR_EQ(buf_str(&out), STR("a b c\xEF\xBF\xBD"));
    buf_drop(&out);
    EXPECT_EQ(alertstate_rank(STR("critical")), 2);
    EXPECT_EQ(alertstate_rank(STR("warning")), 1);
    EXPECT_EQ(alertstate_rank(STR("")), 1);
}

TEST(history_keeps_the_newest) {
    struct alertstate_state s;
    alertstate_new_state(1, &s);
    int64_t now = (int64_t)100 * 24 * 60 * minute_ms;
    size_t total = ALERTSTATE_MAX_HISTORY + 3;
    char key[16];
    for (size_t i = 0; i < total; i++) {
        int len = snprintf(key, sizeof key, "%06zu", i);
        bool added;
        typeof(s.history.value.items) e = ALERTSTATE_MAP_ENTRY(s.history.value, ((str){key, (size_t)len}), &added);
        // The first two are older than ALERTSTATE_KEEP_DAYS; then the oldest of the rest go.
        e->value.resolved = i < 2 ? 1 : now - (int64_t)(total - i);
    }
    alertstate_trim(&s, now);
    CHECK_EQ(s.history.value.len, ALERTSTATE_MAX_HISTORY);
    EXPECT_STR_EQ(buf_str(&s.history.value.items[0].key), STR("000003"));
    EXPECT_STR_EQ(buf_str(&s.history.value.items[ALERTSTATE_MAX_HISTORY - 1].key), STR("010002"));
    decl_drop(&alertstate_state_decl, &s);
}

// ---- The state files and the publisher (contracts_test.go, storage_windows_test.go)

TEST(corrupt_durable_state_is_visible) {
    struct buf dir, state;
    temp_dir(&dir);
    state = path_in(&dir, "state.json");
    struct error err;
    CHECK_EQ(platform_file_write(buf_str(&state), STR("{}"), &err), status_ok);
    struct alertstate_state s;
    EXPECT_EQ(alertstate_read(buf_str(&state), now_ms(), &s, &err), status_failed); // corrupt store treated as healthy
    EXPECT_STR_EQ(str_from(err.text), STR("invalid current alert state file"));
    CHECK_EQ(platform_file_write(buf_str(&state), STR("{\"version\":"), &err), status_ok);
    EXPECT_EQ(alertstate_read(buf_str(&state), now_ms(), &s, &err), status_failed);
    EXPECT(str_starts_with(str_from(err.text), STR("read current alert state: ")));
    buf_drop(&state);
    temp_dir_remove(&dir);
}

TEST(a_saved_state_reads_back) {
    struct buf dir, path;
    temp_dir(&dir);
    path = path_in(&dir, "current.json");
    int64_t now = now_ms();
    struct alertstate_state s;
    struct error err;
    // None there is a new state.
    CHECK_EQ(alertstate_read(buf_str(&path), now, &s, &err), status_ok);
    EXPECT_EQ(s.version, 1);
    EXPECT_STR_EQ(buf_str(&s.cursor), STR("all"));
    // A source with a condition, one without, and an incident closed, as the listener left them.
    struct alertstate_issue i = issue("x", "Down <now>", "critical", now - 2);
    bool added;
    typeof(s.sources.value.items) other = ALERTSTATE_MAP_ENTRY(s.sources.value, STR("other"), &added);
    other->value = (struct alertstate_source){.revision = now, .observed = now, .issues = {.some = true}};
    alertstate_issue_copy(&i, DECL_PUSH(other->value.issues.value, alloc_heap()));
    typeof(s.sources.value.items) test = ALERTSTATE_MAP_ENTRY(s.sources.value, STR("test"), &added);
    test->value = (struct alertstate_source){.revision = now, .observed = now, .issues = {.some = true}};
    struct alertstate_incident h = {.source = text_of("test"), .resolved = now};
    alertstate_issue_copy(&i, &h.issue);
    struct buf id;
    buf_init(&id, alloc_heap());
    alertstate_incident_id(&h, &id);
    typeof(s.history.value.items) e = ALERTSTATE_MAP_ENTRY(s.history.value, buf_str(&id), &added);
    alertstate_incident_copy(&h, &e->value);
    buf_drop(&id);
    decl_drop(&alertstate_incident_decl, &h);
    buf_clear(&s.cursor);
    buf_put(&s.cursor, STR("8"));
    s.attention = 3;
    CHECK_EQ(alertstate_save(buf_str(&path), &alertstate_state_decl, &s, &err), status_ok);
    struct buf text;
    buf_init(&text, alloc_heap());
    CHECK_EQ(platform_file_read(buf_str(&path), &text, &err), status_ok);
    // As Go writes it: < and > escaped, problems left out when there are none.
    EXPECT_CONTAINS(buf_str(&text), "Down \\u003cnow\\u003e");
    EXPECT(str_find(buf_str(&text), STR("problems")) == text.len);
    EXPECT(str_starts_with(buf_str(&text), STR("{\"version\":1,")));
    buf_drop(&text);
    struct alertstate_state back;
    CHECK_EQ(alertstate_read(buf_str(&path), now, &back, &err), status_ok);
    EXPECT_STR_EQ(buf_str(&back.cursor), STR("8"));
    EXPECT_EQ(back.sources.value.len, 2);
    EXPECT_EQ(back.sources.value.items[0].value.issues.value.len, 1);
    EXPECT_EQ(back.history.value.len, 1);
    EXPECT_EQ(back.attention, 3);
    decl_drop(&alertstate_state_decl, &back);
    // A saved incident under another ID is refused.
    struct buf *key = &s.history.value.items[0].key;
    buf_clear(key);
    buf_put(key, STR("0000"));
    CHECK_EQ(alertstate_save(buf_str(&path), &alertstate_state_decl, &s, &err), status_ok);
    EXPECT_EQ(alertstate_read(buf_str(&path), now, &back, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("invalid saved incident 0000"));
    decl_drop(&alertstate_issue_decl, &i);
    decl_drop(&alertstate_state_decl, &s);
    buf_drop(&path);
    temp_dir_remove(&dir);
}

// A viewer holding current.json open must not stop the listener replacing it (AHT-219): with a
// plain read and rename the replace failed "Access is denied".
TEST(atomic_replaces_a_file_a_viewer_has_open) {
    struct buf dir, state;
    temp_dir(&dir);
    state = path_in(&dir, "current.json");
    struct error err;
    CHECK_EQ(alertstate_atomic(buf_str(&state), STR("old"), &err), status_ok);
    // How read opens it.
    struct platform_file viewer;
    CHECK_EQ(platform_file_open(buf_str(&state), platform_open_read, &viewer, &err), status_ok);
    EXPECT_EQ(alertstate_atomic(buf_str(&state), STR("new"), &err), status_ok); // replace while a viewer reads
    platform_file_close(&viewer);
    struct buf got;
    buf_init(&got, alloc_heap());
    CHECK_EQ(platform_file_read(buf_str(&state), &got, &err), status_ok);
    EXPECT_STR_EQ(buf_str(&got), STR("new"));
    buf_drop(&got);
    buf_drop(&state);
    temp_dir_remove(&dir);
}

// Where the test's publisher puts: refused while down, else each put's copy kept.
struct putting {
    bool down;
    size_t puts;
    alertstate_current_list current;
    alertstate_incident_list closed;
};

static void putting_clear(struct putting *t) {
    for (size_t i = 0; i < t->current.len; i++) {
        decl_drop(&alertstate_issue_decl, &t->current.items[i]);
    }
    t->current.len = 0;
    for (size_t i = 0; i < t->closed.len; i++) {
        decl_drop(&alertstate_incident_decl, &t->closed.items[i]);
    }
    t->closed.len = 0;
}

static void putting_drop(struct putting *t) {
    putting_clear(t);
    if (t->current.items != nullptr) {
        ALLOC_DROP(t->current.a, t->current.items, t->current.cap);
    }
    if (t->closed.items != nullptr) {
        ALLOC_DROP(t->closed.a, t->closed.items, t->closed.cap);
    }
}

STATUS static enum status put_of_test(void *ctx, str source, const struct alertstate_issue *current, size_t count,
                               const struct alertstate_incident *closed, size_t closed_count, struct error *err) {
    struct putting *t = ctx;
    EXPECT_STR_EQ(source, STR("test"));
    if (t->down) {
        error_set(err, "the house can't take a change now");
        return status_failed;
    }
    t->puts++;
    putting_clear(t);
    for (size_t i = 0; i < count; i++) {
        alertstate_issue_copy(&current[i], DECL_PUSH(t->current, alloc_heap()));
    }
    for (size_t i = 0; i < closed_count; i++) {
        alertstate_incident_copy(&closed[i], DECL_PUSH(t->closed, alloc_heap()));
    }
    return status_ok;
}

static int64_t clock_of(void *ctx) {
    return *(const int64_t *)ctx;
}

TEST(publisher_puts_latest_state_and_history_after_restart) {
    struct buf dir, file;
    temp_dir(&dir);
    file = path_in(&dir, "published.json");
    struct error err;
    struct putting t = {.down = true};
    int64_t now = now_ms();
    struct alertstate_publisher p = {
        .file = buf_str(&file),
        .source = STR("test"),
        .put = put_of_test,
        .put_ctx = &t,
        .now = clock_of,
        .now_ctx = &now,
    };
    struct alertstate_issue i = issue("x", "Down", "warning", 0);
    EXPECT_EQ(alertstate_publish(&p, &i, 1, &err), status_failed); // the put refused
    EXPECT_STR_EQ(str_from(err.text), STR("the house can't take a change now"));
    // The state was kept before the put.
    EXPECT(platform_file_exists(buf_str(&file)));
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&p, &i, 1, &err), status_failed);
    t.down = false;
    now += minute_ms;
    // A new publisher models a process restart: the condition cleared before it was ever put.
    struct alertstate_publisher restarted = p;
    CHECK_EQ(alertstate_publish(&restarted, nullptr, 0, &err), status_ok);
    EXPECT_EQ(t.puts, 1);
    EXPECT_EQ(t.current.len, 0); // obsolete current state put
    CHECK_EQ(t.closed.len, 1);
    const struct alertstate_incident *h = &t.closed.items[0];
    EXPECT_STR_EQ(buf_str(&h->source), STR("test"));
    EXPECT_EQ(h->resolved - h->issue.since, 2 * minute_ms); // occurrence time reset on repeat
    CHECK_EQ(alertstate_publish(&restarted, nullptr, 0, &err), status_ok);
    EXPECT_EQ(t.puts, 2);
    EXPECT_EQ(t.closed.len, 0); // a closed one put twice
    // A condition keeps its start while it lasts.
    CHECK_EQ(alertstate_publish(&restarted, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    int64_t since = t.current.items[0].since;
    EXPECT_EQ(since, now);
    now += minute_ms;
    CHECK_EQ(alertstate_publish(&restarted, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    EXPECT_EQ(t.current.items[0].since, since);
    decl_drop(&alertstate_issue_decl, &i);
    putting_drop(&t);
    buf_drop(&file);
    temp_dir_remove(&dir);
}

// The test's put as get reads it back: the conditions it last took as current.
STATUS static enum status get_of_test(void *ctx, str source, struct alertstate_published *out, struct error *err) {
    struct putting *t = ctx;
    EXPECT_STR_EQ(source, STR("test"));
    if (t->down) {
        error_set(err, "the house can't be read now");
        return status_failed;
    }
    for (size_t i = 0; i < t->current.len; i++) {
        alertstate_issue_copy(&t->current.items[i], DECL_PUSH(out->current.value, alloc_heap()));
    }
    return status_ok;
}

TEST(a_publisher_with_get_takes_its_state_back_from_where_it_puts) {
    struct putting t = {};
    int64_t now = now_ms();
    struct alertstate_publisher p = {
        .source = STR("test"),
        .put = put_of_test,
        .put_ctx = &t,
        .now = clock_of,
        .now_ctx = &now,
        .get = get_of_test,
        .get_ctx = &t,
    };
    struct error err;
    struct alertstate_issue i = issue("x", "Down", "warning", 0);
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    int64_t since = t.current.items[0].since;
    EXPECT_EQ(since, now);
    // Another publisher of the source (the lease moved to another PC) keeps the start: it is where it was put.
    now += minute_ms;
    struct alertstate_publisher moved = p;
    CHECK_EQ(alertstate_publish(&moved, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    EXPECT_EQ(t.current.items[0].since, since);
    EXPECT_EQ(t.closed.len, 0);
    // A put refused holds nothing: the next finds it still current, and closes it.
    t.down = true;
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&moved, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("the house can't be read now"));
    t.down = false;
    now += minute_ms;
    CHECK_EQ(alertstate_publish(&moved, nullptr, 0, &err), status_ok);
    EXPECT_EQ(t.current.len, 0);
    CHECK_EQ(t.closed.len, 1);
    EXPECT_EQ(t.closed.items[0].issue.since, since);
    EXPECT_EQ(t.closed.items[0].resolved, now);
    decl_drop(&alertstate_issue_decl, &i);
    putting_drop(&t);
}

// With a file and get: held in the file while get doesn't answer, and get's state once it does, whatever the file has.
TEST(a_publisher_with_both_holds_while_cut_off_and_needs_no_file_while_it_isnt) {
    struct buf dir, file;
    temp_dir(&dir);
    file = path_in(&dir, "published.json");
    struct error err;
    struct putting t = {.down = true};
    int64_t now = now_ms();
    const int64_t began = now;
    struct alertstate_publisher p = {
        .file = buf_str(&file),
        .source = STR("test"),
        .put = put_of_test,
        .put_ctx = &t,
        .now = clock_of,
        .now_ctx = &now,
        .get = get_of_test,
        .get_ctx = &t,
    };
    struct alertstate_issue i = issue("x", "Down", "warning", 0);
    EXPECT_EQ(alertstate_publish(&p, &i, 1, &err), status_failed); // held
    t.down = false;
    now += minute_ms;
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    EXPECT_EQ(t.current.items[0].since, began); // from when it began, once
    EXPECT_EQ(t.closed.len, 0);
    // The file is lost: what it was of is found where it was put, and closed there.
    CHECK_EQ(platform_file_write(buf_str(&file), STR("{\"revision\":0}"), &err), status_ok);
    now += minute_ms;
    CHECK_EQ(alertstate_publish(&p, nullptr, 0, &err), status_ok);
    EXPECT_EQ(t.current.len, 0);
    CHECK_EQ(t.closed.len, 1);
    EXPECT_EQ(t.closed.items[0].issue.since, began);
    // Another PC closed it where it was put: the same again is a new one, not the one that is over.
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    struct alertstate_publisher other = p;
    other.file = STR("");
    CHECK_EQ(alertstate_publish(&other, nullptr, 0, &err), status_ok);
    now += minute_ms;
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    EXPECT_EQ(t.current.items[0].since, now);
    EXPECT_EQ(t.closed.len, 0);
    // Began and over while cut off: it goes there as one that closed.
    CHECK_EQ(alertstate_publish(&p, nullptr, 0, &err), status_ok);
    t.down = true;
    EXPECT_EQ(alertstate_publish(&p, &i, 1, &err), status_failed);
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&p, nullptr, 0, &err), status_failed);
    t.down = false;
    CHECK_EQ(alertstate_publish(&p, nullptr, 0, &err), status_ok);
    CHECK_EQ(t.closed.len, 1);
    EXPECT_EQ(t.closed.items[0].resolved, now);
    // Current there, then over and back while cut off: the first is closed, once, and the second is current.
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    const int64_t first = t.current.items[0].since;
    t.down = true;
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&p, nullptr, 0, &err), status_failed);
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&p, &i, 1, &err), status_failed);
    t.down = false;
    CHECK_EQ(alertstate_publish(&p, &i, 1, &err), status_ok);
    CHECK_EQ(t.current.len, 1);
    EXPECT_EQ(t.current.items[0].since, now);
    CHECK_EQ(t.closed.len, 1);
    EXPECT_EQ(t.closed.items[0].issue.since, first);
    EXPECT_EQ(t.closed.items[0].resolved, now - minute_ms);
    decl_drop(&alertstate_issue_decl, &i);
    putting_drop(&t);
    buf_drop(&file);
    temp_dir_remove(&dir);
}

TEST(publisher_needs_a_sound_file_and_source) {
    struct buf dir, file;
    temp_dir(&dir);
    file = path_in(&dir, "published.json");
    struct error err;
    struct putting t = {};
    struct alertstate_publisher p = {
        .file = buf_str(&file),
        .source = STR("test"),
        .put = put_of_test,
        .put_ctx = &t,
    };
    CHECK_EQ(platform_file_write(buf_str(&file), STR("{\"revision\":0,\"current\":[]}"), &err), status_ok);
    EXPECT_EQ(alertstate_publish(&p, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("invalid persisted producer state"));
    // A source that isn't a valid one is refused before anything is kept or put.
    CHECK_EQ(platform_file_remove(buf_str(&file), &err), status_ok);
    p.source = STR(" spaced");
    EXPECT_EQ(alertstate_publish(&p, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("alert source sent an invalid state envelope"));
    EXPECT(!platform_file_exists(buf_str(&file)));
    EXPECT_EQ(t.puts, 0);
    struct buf lock = path_in(&dir, "published.json.lock");
    CHECK_EQ(platform_file_remove(buf_str(&lock), &err), status_ok);
    buf_drop(&lock);
    putting_drop(&t);
    buf_drop(&file);
    temp_dir_remove(&dir);
}
