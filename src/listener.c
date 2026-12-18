// The alerts listener's stop event (Go's listener_windows.go and listener_other.go): the listener
// makes a named event and ends when it is set; home-sync sets it to ask the listener to exit
// (TMUX-101). The event is the Go's, by the same name, so a Go listener stops for a C home-sync and
// a C listener for a Go one. The event is ix/platform's (named.h); a NUL in the name is Go's
// syscall.EINVAL there too.
#include <stdlib.h>
#include <string.h>

#include "internal.h"

#include "platform/named.h"
#include "platform/thread.h"

// A listener's wait on its stop event: the event stays held for the program's life, as the Go's
// does, so it exists as long as the listener runs.
struct waiter {
    struct platform_named_event *event;
    struct netclient_cancel *cancel; // the waiter's own reference
    struct platform_thread *thread;
    struct waiter *next;
};

static struct platform_mutex waiters_lock = PLATFORM_MUTEX_INIT;
static struct waiter *waiters;

static void wait_for_stop(void *arg) {
    struct waiter *w = arg;
    platform_named_event_wait(w->event);
    netclient_cancel_cancel(w->cancel);
}

#ifdef TEST_BUILD
// The test build's leak list counts each waiter, which the program keeps: at exit each is ended,
// its event set (it is the program's own), and given back.
static void end_waiters(void) {
    platform_mutex_lock(&waiters_lock);
    struct waiter *w = waiters;
    waiters = nullptr;
    platform_mutex_unlock(&waiters_lock);
    while (w != nullptr) {
        struct waiter *next = w->next;
        platform_named_event_set(w->event);
        platform_thread_join(w->thread);
        netclient_cancel_unref(w->cancel);
        platform_named_event_close(w->event);
        ALLOC_DROP(alloc_heap(), w, 1);
        w = next;
    }
}
#endif

// The stop event's name, its own to drop.
static struct buf stop_name(str socket) {
    struct buf name;
    buf_init(&name, alloc_heap());
    alertstate_listener_stop(socket, &name);
    return name;
}

STATUS static enum status not_here(struct error *err) {
    error_set(err, "the alerts listener requires Windows");
    return status_failed;
}

enum status alertstate_stop_requested(str socket, struct netclient_cancel **out, struct error *err) {
    *out = nullptr;
    if (!PLATFORM_NAMED_OBJECTS) {
        return not_here(err);
    }
    struct buf name = stop_name(socket);
    struct platform_named_event *event;
    enum status made = platform_named_event_make(buf_str(&name), &event, err);
    buf_drop(&name);
    if (made != status_ok) {
        return status_failed;
    }
    struct netclient_cancel *cancel = netclient_cancel_new();
    struct waiter *w = ALLOC(alloc_heap(), struct waiter, 1);
    *w = (struct waiter){.event = event, .cancel = netclient_cancel_ref(cancel)};
    // Held while the thread starts, so end_waiters never meets a waiter without its thread.
    platform_mutex_lock(&waiters_lock);
    if (platform_thread_start(wait_for_stop, w, 0, "alertstate-stop", &w->thread, err) != status_ok) {
        platform_mutex_unlock(&waiters_lock);
        netclient_cancel_unref(w->cancel);
        netclient_cancel_unref(cancel);
        platform_named_event_close(event);
        ALLOC_DROP(alloc_heap(), w, 1);
        return status_failed;
    }
#ifdef TEST_BUILD
    static bool registered;
    if (!registered) {
        registered = true;
        if (atexit(end_waiters) != 0) {
            fault("alertstate: atexit failed");
        }
    }
#endif
    w->next = waiters;
    waiters = w;
    platform_mutex_unlock(&waiters_lock);
    *out = cancel;
    return status_ok;
}

enum status alertstate_request_stop(str socket, bool *sent, struct error *err) {
    *sent = false;
    if (!PLATFORM_NAMED_OBJECTS) {
        return not_here(err);
    }
    struct buf name = stop_name(socket);
    enum status s = platform_named_event_signal(buf_str(&name), sent, err);
    buf_drop(&name);
    return s;
}
