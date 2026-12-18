// The Rust's tests (rust/src/tests.rs and tests_publish.rs: the Go package's contracts_test.go,
// expectby_test.go, catalog_test.go and storage_windows_test.go carried over), the publisher's
// against a stand-in ntfy on a local port (server.h), and tests of what the Rust left to its
// comparisons with the Go: the refusals' words, the state file read back, history's trim, the
// catalog's checks and the IDs.
#include "alertstate.h"

#include <test_harness.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "../src/internal.h"
#include "platform/core.h"
#include "platform/file.h"
#include "server.h"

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

// The port of a stand-in's "127.0.0.1:<port>".
static uint16_t addr_port(const char *addr) {
    str a = str_from(addr);
    uint32_t port = 0;
    for (size_t i = str_find(a, STR(":")) + 1; i < a.len; i++) {
        port = port * 10 + (uint32_t)(a.ptr[i] - '0');
    }
    return (uint16_t)port;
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

// A snapshot from source "test" at revision rev (observed then too) of copies of the issues.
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

static struct alertstate_message snapshot(int64_t rev, const struct alertstate_issue *issues, size_t count) {
    return snapshot_of("test", rev, issues, count);
}

// Folds one message in, then gives it back.
static bool apply_one(struct alertstate_state *s, struct alertstate_message m, const char *cursor, int64_t now) {
    bool changed = alertstate_apply_batch(s, &m, 1, str_from(cursor), now);
    decl_drop(&alertstate_message_decl, &m);
    return changed;
}

static size_t issues_of(const struct alertstate_state *s, const char *source) {
    typeof(s->sources.value.items) e = ALERTSTATE_MAP_FIND(s->sources.value, str_from(source));
    if (e == nullptr) {
        fault("no source %s", source);
    }
    const struct alertstate_source *st = &e->value;
    return st->issues.some ? st->issues.value.len : 0;
}

static size_t history_len(const struct alertstate_state *s) {
    return s->history.some ? s->history.value.len : 0;
}

static size_t local_len(const struct alertstate_state *s) {
    return s->local.some ? s->local.value.len : 0;
}

static struct alertstate_catalog one_source(const char *id, const char *name, int64_t max_age) {
    struct alertstate_catalog c = {.sources = {.some = true}};
    struct alertstate_source_spec *spec = DECL_PUSH(c.sources.value, alloc_heap());
    spec->id = text_of(id);
    spec->name = text_of(name);
    spec->max_age = max_age;
    return c;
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

// ---- The model (contracts_test.go, expectby_test.go, catalog_test.go)

TEST(current_is_authoritative_and_does_not_expire) {
    int64_t now = now_ms();
    struct alertstate_state s;
    alertstate_new_state(now, &s);
    struct alertstate_issue i = issue("light/1", "Light is down", "warning", now);
    EXPECT(apply_one(&s, snapshot(now, &i, 1), "1", now)); // new issue needs attention
    (void)apply_one(&s, snapshot(now + minute_ms, &i, 1), "2", now);
    EXPECT_EQ(s.attention, 1); // repeat snapshot rang again
    alertstate_trim(&s, now + (int64_t)90 * 24 * 60 * minute_ms);
    EXPECT_EQ(issues_of(&s, "test"), 1); // active condition expired
    (void)apply_one(&s, snapshot(now + 2 * minute_ms, nullptr, 0), "3", now);
    // Recovery must only resolve.
    EXPECT_EQ(issues_of(&s, "test"), 0);
    EXPECT_EQ(history_len(&s), 1);
    EXPECT_EQ(s.attention, 1);
    (void)apply_one(&s, snapshot(now, &i, 1), "4", now);
    EXPECT_EQ(issues_of(&s, "test"), 0); // old snapshot resurrected a condition
    EXPECT_STR_EQ(buf_str(&s.cursor), STR("4"));
    decl_drop(&alertstate_issue_decl, &i);
    decl_drop(&alertstate_state_decl, &s);
}

TEST(replay_does_not_reopen_resolved_issues) {
    int64_t now = 10;
    struct alertstate_state s;
    alertstate_new_state(now, &s);
    struct alertstate_issue i = issue("x", "Down", "critical", 1);
    struct alertstate_message backlog[] = {snapshot(2, &i, 1), snapshot(3, nullptr, 0)};
    // The backlog must be folded before attention.
    EXPECT(!alertstate_apply_batch(&s, backlog, 2, STR("last"), now));
    EXPECT_EQ(s.attention, 0);
    EXPECT_EQ(history_len(&s), 1);
    decl_drop(&alertstate_message_decl, &backlog[0]);
    decl_drop(&alertstate_message_decl, &backlog[1]);
    (void)apply_one(&s, snapshot(4, &i, 1), "4", now);
    struct alertstate_message resolved = {
        .schema = text_of(ALERTSTATE_SCHEMA),
        .kind = text_of("resolved"),
        .source = text_of("test"),
        .revision = 5,
        .observed = 5,
        .incident = {.some = true, .value = {.source = text_of("test"), .resolved = 5}},
    };
    alertstate_issue_copy(&i, &resolved.incident.value.issue);
    (void)apply_one(&s, resolved, "5", now);
    EXPECT_EQ(issues_of(&s, "test"), 1); // history is not authority to clear current state
    decl_drop(&alertstate_issue_decl, &i);
    decl_drop(&alertstate_state_decl, &s);
}

TEST(incomplete_snapshot_cannot_clear_conditions) {
    const char *missing = "{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"test\",\"revision\":1,"
                          "\"observed\":1}";
    const char *null = "{\"schema\":\"at.alerts/v1\",\"kind\":\"snapshot\",\"source\":\"test\",\"revision\":1,"
                       "\"observed\":1,\"issues\":null}";
    const char *texts[] = {missing, null};
    for (size_t k = 0; k < 2; k++) {
        struct alertstate_message m;
        struct error err;
        EXPECT_EQ(alertstate_decode(str_from(texts[k]), &m, &err), status_failed); // missing or null set accepted
        EXPECT_STR_EQ(str_from(err.text), STR("a complete snapshot requires an explicit issues array"));
    }
    struct alertstate_message good = snapshot(1, nullptr, 0);
    struct buf b;
    buf_init(&b, alloc_heap());
    alertstate_message_json(&good, &b);
    struct alertstate_message m;
    struct error err;
    CHECK_EQ(alertstate_decode(buf_str(&b), &m, &err), status_ok);
    EXPECT(m.issues.some);
    EXPECT_EQ(m.issues.value.len, 0);
    decl_drop(&alertstate_message_decl, &m);
    decl_drop(&alertstate_message_decl, &good);
    buf_drop(&b);
}

TEST(missing_monitoring_never_clears_last_known_issues) {
    int64_t now = now_ms();
    struct alertstate_state s;
    alertstate_new_state(now - 60 * minute_ms, &s);
    struct alertstate_catalog c = one_source("test", "Test monitor", 60);
    (void)alertstate_reconcile(&s, &c, true, 0, STR(""), now);
    EXPECT_EQ(local_len(&s), 1); // stale source hidden
    (void)alertstate_reconcile(&s, &c, false, now, STR("offline"), now + 6 * minute_ms);
    // Transport loss resolved an unknown source.
    EXPECT_EQ(local_len(&s), 2);
    EXPECT_EQ(history_len(&s), 0);
    (void)apply_one(&s, snapshot(now + 7 * minute_ms, nullptr, 0), "x", now);
    (void)alertstate_reconcile(&s, &c, true, 0, STR(""), now + 7 * minute_ms);
    // Recovery did not resolve monitoring issues.
    EXPECT_EQ(local_len(&s), 0);
    EXPECT_EQ(history_len(&s), 2);
    decl_drop(&alertstate_catalog_decl, &c);
    decl_drop(&alertstate_state_decl, &s);
}

TEST(a_source_that_passes_its_expect_by_is_reported) {
    int64_t now = 1'793'829'600'000; // 2026-11-04 22:00 UTC
    struct alertstate_catalog c = one_source("home-sync/treadmill", "Home sync \xC2\xB7 treadmill", 0);
    struct alertstate_state s;
    alertstate_new_state(now, &s);
    struct alertstate_message dark = snapshot_of("home-sync/treadmill", 1, nullptr, 0);
    dark.observed = now;
    dark.expect_by = now + 20 * minute_ms;
    (void)apply_one(&s, dark, "1", now);
    EXPECT(!alertstate_reconcile(&s, &c, true, 0, STR(""), now + 19 * minute_ms)); // reported before its time
    int64_t late = now + 21 * minute_ms;
    // No attention for a source that did not come back.
    EXPECT(alertstate_reconcile(&s, &c, true, 0, STR(""), late));
    typeof(s.local.value.items) late_issue = ALERTSTATE_MAP_FIND(s.local.value, STR("source/home-sync/treadmill"));
    CHECK(late_issue != nullptr);
    EXPECT_CONTAINS(buf_str(&late_issue->value.title), "has not reported back");
    struct alertstate_message back = snapshot_of("home-sync/treadmill", 2, nullptr, 0);
    back.observed = late;
    (void)apply_one(&s, back, "2", late);
    (void)alertstate_reconcile(&s, &c, true, 0, STR(""), late + minute_ms);
    EXPECT_EQ(local_len(&s), 0); // still reported after it came back
    decl_drop(&alertstate_catalog_decl, &c);
    decl_drop(&alertstate_state_decl, &s);
}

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

// The house's catalog is its monitors and each PC job that has reported, named for its PC; another
// source, or a malformed ID, is not a job of a PC.
TEST(the_house_catalog) {
    // In key order, as a state's map holds them.
    const char *seen[] = {
        "alerts/treadmill", "at-update/nelsonpc", "event-logs/nelsonpc", "home-sync/",
        "home-sync/a/b",    "home-sync/upstairspc", "lights/hubitat",
    };
    struct alertstate_state s;
    alertstate_new_state(1, &s);
    for (size_t i = 0; i < sizeof seen / sizeof seen[0]; i++) {
        bool added;
        (void)ALERTSTATE_MAP_ENTRY(s.sources.value, str_from(seen[i]), &added);
    }
    struct alertstate_catalog c;
    alertstate_house_catalog(&s, &c);
    struct {
        const char *id, *name;
        int64_t max_age;
    } want[] = {
        {"homesvc/nas", "Home services", 600},
        {"openbao/nas", "Secret store monitoring", 900},
        {"lights/hubitat", "Light monitoring", 5400},
        {"pcloud-sync/nas", "pCloud sync", 90000},
        {"alerts/treadmill", "Alerts \xC2\xB7 treadmill", 0},
        {"event-logs/nelsonpc", "Event logs \xC2\xB7 nelsonpc", 0},
        {"home-sync/upstairspc", "Home sync \xC2\xB7 upstairspc", 0},
    };
    CHECK(c.sources.some);
    CHECK_EQ(c.sources.value.len, sizeof want / sizeof want[0]);
    for (size_t i = 0; i < c.sources.value.len; i++) {
        EXPECT_STR_EQ(buf_str(&c.sources.value.items[i].id), str_from(want[i].id));
        EXPECT_STR_EQ(buf_str(&c.sources.value.items[i].name), str_from(want[i].name));
        EXPECT_EQ(c.sources.value.items[i].max_age, want[i].max_age);
    }
    decl_drop(&alertstate_catalog_decl, &c);
    alertstate_house_catalog(nullptr, &c);
    EXPECT_EQ(c.sources.value.len, alertstate_house_source_count); // no state
    decl_drop(&alertstate_catalog_decl, &c);
    decl_drop(&alertstate_state_decl, &s);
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
    EXPECT_STR_EQ(alertstate_trim_space(STR(" \xC2\xA0tok\xE2\x80\x80\n")), STR("tok"));
    EXPECT_STR_EQ(alertstate_trim_space(STR("  ")), STR(""));
}

TEST(the_listeners_names) {
    struct buf b;
    buf_init(&b, alloc_heap());
    alertstate_listener_lock(STR("\\\\.\\pipe\\at:x/y"), &b);
    EXPECT_STR_EQ(buf_str(&b), STR("Local\\at-alerts-__._pipe_at_x_y"));
    buf_clear(&b);
    alertstate_listener_stop(STR("s"), &b);
    EXPECT_STR_EQ(buf_str(&b), STR("Local\\at-alerts-stop-s"));
    buf_drop(&b);
}

TEST(a_catalog_is_checked) {
    struct {
        const char *json, *why;
    } cases[] = {
        {"{}", "no alert sources are configured"},
        {"{\"sources\":[]}", "no alert sources are configured"},
        {"{\"sources\":[{\"id\":\"a\",\"name\":\"\"}]}", "invalid alert source configuration"},
        {"{\"sources\":[{\"id\":\"a\",\"name\":\"A\",\"max_age_seconds\":-1}]}", "invalid alert source configuration"},
        {"{\"sources\":[{\"id\":\"a\",\"name\":\"A\"},{\"id\":\"a\",\"name\":\"B\"}]}",
         "invalid alert source configuration"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct alertstate_catalog c;
        struct error err;
        EXPECT_EQ(alertstate_parse_catalog(str_from(cases[i].json), &c, &err), status_failed);
        EXPECT_STR_EQ(str_from(err.text), str_from(cases[i].why));
    }
    struct buf dir, path;
    temp_dir(&dir);
    path = path_in(&dir, "catalog.json");
    struct alertstate_catalog c;
    struct error err;
    EXPECT_EQ(alertstate_read_catalog(buf_str(&path), &c, &err), status_failed);
    EXPECT(str_starts_with(str_from(err.text), STR("alert source configuration: ")));
    CHECK_EQ(platform_file_write(buf_str(&path), STR("{\"sources\":[{\"id\":\"a\",\"name\":\"A\",\"max_age_seconds\":60}]}"),
                                 &err),
             status_ok);
    CHECK_EQ(alertstate_read_catalog(buf_str(&path), &c, &err), status_ok);
    EXPECT_EQ(c.sources.value.len, 1);
    EXPECT_EQ(c.sources.value.items[0].max_age, 60);
    decl_drop(&alertstate_catalog_decl, &c);
    buf_drop(&path);
    temp_dir_remove(&dir);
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
    struct alertstate_issue i = issue("x", "Down <now>", "critical", now - 2);
    (void)apply_one(&s, snapshot(now - 1, &i, 1), "7", now);
    (void)apply_one(&s, snapshot(now, nullptr, 0), "8", now);
    (void)apply_one(&s, snapshot_of("other", now, &i, 1), "", now);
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
    EXPECT_EQ(issues_of(&back, "other"), 1);
    EXPECT_EQ(history_len(&back), 1);
    EXPECT_EQ(back.attention, s.attention);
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

struct outage {
    struct platform_mutex lock;
    bool unavailable;
};

static void maybe_unavailable(void *ctx, size_t hit, const struct seen *req, struct conn *c) {
    (void)hit, (void)req;
    struct outage *o = ctx;
    platform_mutex_lock(&o->lock);
    bool down = o->unavailable;
    platform_mutex_unlock(&o->lock);
    server_reply(c, down ? 503 : 200, STR(""));
}

static int64_t clock_of(void *ctx) {
    return *(const int64_t *)ctx;
}

// The messages the server was sent since request from, read out of ntfy's publish bodies.
#define ALERTSTATE_PUBLICATION(X) X(string, message, "message")
DECL_RECORD(alertstate_publication, ALERTSTATE_PUBLICATION);
DECL_DESCRIBE(alertstate_publication, ALERTSTATE_PUBLICATION, .defaulted = true);

static size_t sent(struct server *srv, size_t from, struct alertstate_message *out, size_t cap) {
    platform_mutex_lock(&srv->lock);
    size_t n = 0;
    for (size_t i = from; i < srv->seen_count && n < cap; i++) {
        EXPECT_STR_EQ(buf_str(&srv->seen[i].authorization), STR("Bearer private")); // missing authentication
        struct alertstate_publication p = {};
        struct error err;
        bool read = decl_json_read(&alertstate_publication_decl, buf_str(&srv->seen[i].body), &p, alloc_heap(), &err) == status_ok;
        EXPECT(read);
        bool decoded = read && alertstate_decode(buf_str(&p.message), &out[n], &err) == status_ok;
        EXPECT(decoded);
        if (read) {
            decl_drop(&alertstate_publication_decl, &p);
        }
        if (decoded) {
            n++;
        }
    }
    platform_mutex_unlock(&srv->lock);
    return n;
}

static size_t seen_count(struct server *srv) {
    platform_mutex_lock(&srv->lock);
    size_t n = srv->seen_count;
    platform_mutex_unlock(&srv->lock);
    return n;
}

TEST(publisher_sends_latest_state_before_history_after_restart) {
    struct buf dir, token, file;
    temp_dir(&dir);
    token = path_in(&dir, "token");
    file = path_in(&dir, "published.json");
    struct error err;
    CHECK_EQ(platform_file_write(buf_str(&token), STR("private"), &err), status_ok);
    struct outage o = {.unavailable = true};
    platform_mutex_init(&o.lock);
    struct server *srv = server_start(maybe_unavailable, &o);
    int64_t now = now_ms();
    struct netclient_options options = {.no_retry = true};
    struct netclient_client *client = netclient_client_new(&options);
    struct alertstate_publisher p = {
        .file = buf_str(&file),
        .source = STR("test"),
        .stand_in = addr_port(srv->addr),
        .token_file = buf_str(&token),
        .client = client,
        .now = clock_of,
        .now_ctx = &now,
    };
    struct alertstate_issue i = issue("x", "Down", "warning", 0);
    EXPECT_EQ(alertstate_publish(&p, nullptr, &i, 1, &err), status_failed); // outage succeeded
    EXPECT_STR_EQ(str_from(err.text), STR("alert-state delivery answered 503 Service Unavailable"));
    now += minute_ms;
    EXPECT_EQ(alertstate_publish(&p, nullptr, &i, 1, &err), status_failed); // outage succeeded
    platform_mutex_lock(&o.lock);
    o.unavailable = false;
    platform_mutex_unlock(&o.lock);
    now += minute_ms;
    size_t from = seen_count(srv);
    // A new publisher models process restart and recovery before delivery.
    struct alertstate_publisher restarted = p;
    CHECK_EQ(alertstate_publish(&restarted, nullptr, nullptr, 0, &err), status_ok);
    struct alertstate_message received[4] = {};
    size_t n = sent(srv, from, received, 4);
    // Obsolete current state replayed?
    CHECK_EQ(n, 2);
    EXPECT_STR_EQ(buf_str(&received[0].kind), STR("snapshot"));
    EXPECT_EQ(received[0].issues.value.len, 0);
    EXPECT_STR_EQ(buf_str(&received[1].kind), STR("resolved"));
    CHECK(received[1].incident.some);
    const struct alertstate_incident *h = &received[1].incident.value;
    EXPECT_EQ(h->resolved - h->issue.since, 2 * minute_ms); // occurrence time reset on repeat
    for (size_t k = 0; k < n; k++) {
        decl_drop(&alertstate_message_decl, &received[k]);
    }
    from = seen_count(srv);
    CHECK_EQ(alertstate_publish(&restarted, nullptr, nullptr, 0, &err), status_ok);
    n = sent(srv, from, received, 4);
    EXPECT_EQ(n, 1); // acknowledged incident repeated
    for (size_t k = 0; k < n; k++) {
        decl_drop(&alertstate_message_decl, &received[k]);
    }
    decl_drop(&alertstate_issue_decl, &i);
    netclient_client_free(client);
    server_stop(srv);
    platform_mutex_finish(&o.lock);
    buf_drop(&token);
    buf_drop(&file);
    temp_dir_remove(&dir);
}

TEST(publisher_needs_its_credential_and_a_sound_file) {
    struct buf dir, token, file;
    temp_dir(&dir);
    token = path_in(&dir, "token");
    file = path_in(&dir, "published.json");
    struct error err;
    CHECK_EQ(platform_file_write(buf_str(&token), STR(" \n"), &err), status_ok);
    struct alertstate_publisher p = {
        .file = buf_str(&file),
        .source = STR("test"),
        .stand_in = 9,
        .token_file = buf_str(&token),
    };
    EXPECT_EQ(alertstate_publish(&p, nullptr, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("alert-state credential is missing"));
    // The state was kept before the send.
    EXPECT(platform_file_exists(buf_str(&file)));
    CHECK_EQ(platform_file_write(buf_str(&file), STR("{\"revision\":0,\"current\":[]}"), &err), status_ok);
    EXPECT_EQ(alertstate_publish(&p, nullptr, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("invalid persisted producer state"));
    // A source that isn't a valid one is refused before anything is kept.
    CHECK_EQ(platform_file_remove(buf_str(&file), &err), status_ok);
    p.source = STR(" spaced");
    EXPECT_EQ(alertstate_publish(&p, nullptr, nullptr, 0, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("alert source sent an invalid state envelope"));
    EXPECT(!platform_file_exists(buf_str(&file)));
    struct buf lock = path_in(&dir, "published.json.lock");
    CHECK_EQ(platform_file_remove(buf_str(&lock), &err), status_ok);
    buf_drop(&lock);
    buf_drop(&token);
    buf_drop(&file);
    temp_dir_remove(&dir);
}

// ---- The stop event

#ifdef _WIN32
// No Go test: the stop event set by alertstate_request_stop ends what alertstate_stop_requested
// gave, a set left from an earlier listener is cleared, and no event answers false.
TEST(the_stop_event_ends_the_listener) {
    char socket[96];
    int len = snprintf(socket, sizeof socket, "\\\\.\\pipe\\alertstate-test-%" PRIu32, platform_process_id());
    str name = {socket, (size_t)len};
    struct error err;
    bool sent_stop = true;
    CHECK_EQ(alertstate_request_stop(name, &sent_stop, &err), status_ok);
    EXPECT(!sent_stop); // no listener, yet a stop was sent
    struct netclient_cancel *first = nullptr;
    CHECK_EQ(alertstate_stop_requested(name, &first, &err), status_ok);
    CHECK_EQ(alertstate_request_stop(name, &sent_stop, &err), status_ok);
    EXPECT(sent_stop);
    EXPECT_EQ(netclient_cancel_wait(first), netclient_ended_canceled);
    // A second listener on the same socket starts with the old set cleared.
    struct netclient_cancel *second = nullptr;
    CHECK_EQ(alertstate_stop_requested(name, &second, &err), status_ok);
    struct netclient_cancel *pause = netclient_cancel_new();
    (void)netclient_cancel_sleep(pause, 50);
    netclient_cancel_unref(pause);
    EXPECT_EQ(netclient_cancel_ended(second), netclient_ended_not); // an earlier stop ended a new listener
    CHECK_EQ(alertstate_request_stop(name, &sent_stop, &err), status_ok);
    EXPECT(sent_stop);
    EXPECT_EQ(netclient_cancel_wait(second), netclient_ended_canceled);
    netclient_cancel_unref(first);
    netclient_cancel_unref(second);
    struct netclient_cancel *none = nullptr;
    EXPECT_EQ(alertstate_stop_requested((str){"a\0b", 3}, &none, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("invalid argument"));
}
#else
TEST(the_listener_is_windows_only) {
    struct error err;
    struct netclient_cancel *c = nullptr;
    EXPECT_EQ(alertstate_stop_requested(STR("s"), &c, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("the alerts listener requires Windows"));
    bool sent_stop = true;
    EXPECT_EQ(alertstate_request_stop(STR("s"), &sent_stop, &err), status_failed);
    EXPECT_STR_EQ(str_from(err.text), STR("the alerts listener requires Windows"));
}
#endif
