// house: os
// The alerts listener's stop event (Go's listener_windows.go and listener_other.go): the listener
// makes a named event and ends when it is set; home-sync sets it to ask the listener to exit
// (TMUX-101). The event is the Go's, by the same name, so a Go listener stops for a C home-sync and
// a C listener for a Go one. ix/platform has no named events, and this is the one library that
// needs them, so the calls stay in this OS file of its own (kb c-world-platforms).
#include <stdlib.h>
#include <string.h>

#include "internal.h"

#ifdef _WIN32

#include <windows.h>

#include "platform/thread.h"

// A failed call's error, worded as Go's syscall.Errno words it: the system's message in US English
// (or the user's language), its line end trimmed.
static void os_error(struct error *err, DWORD code) {
    wchar_t text[300];
    DWORD flags = FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_ARGUMENT_ARRAY | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD n = FormatMessageW(flags, nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), text,
                             sizeof text / sizeof text[0], nullptr);
    if (n == 0) {
        n = FormatMessageW(flags, nullptr, code, 0, text, sizeof text / sizeof text[0], nullptr);
    }
    if (n == 0) {
        error_set(err, "winapi error #%lu", (unsigned long)code);
        return;
    }
    while (n > 0 && (text[n - 1] == L'\n' || text[n - 1] == L'\r')) {
        n--;
    }
    char utf8[1024];
    int len = WideCharToMultiByte(CP_UTF8, 0, text, (int)n, utf8, (int)sizeof utf8, nullptr, nullptr);
    error_set(err, "%.*s", len, utf8);
}

// The stop event's name as Windows takes it, its own to drop with name_drop.
struct wide {
    wchar_t *w;
    size_t count;
};

// A NUL in the name is Go's syscall.EINVAL.
STATUS static enum status name_of(str socket, struct wide *out, struct error *err) {
    struct buf name;
    buf_init(&name, alloc_heap());
    alertstate_listener_stop(socket, &name);
    if (memchr(name.ptr, 0, name.len) != nullptr) {
        buf_drop(&name);
        error_set(err, "invalid argument");
        return status_failed;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, name.ptr, (int)name.len, nullptr, 0);
    out->count = (size_t)n + 1;
    out->w = ALLOC(alloc_heap(), wchar_t, out->count);
    (void)MultiByteToWideChar(CP_UTF8, 0, name.ptr, (int)name.len, out->w, n);
    out->w[n] = L'\0';
    buf_drop(&name);
    return status_ok;
}

static void name_drop(struct wide *name) {
    ALLOC_DROP(alloc_heap(), name->w, name->count);
}

// A listener's wait on its stop event: the handle stays open for the program's life, as the Go's
// does, so the event exists as long as the listener runs.
struct waiter {
    HANDLE event;
    struct netclient_cancel *cancel; // the waiter's own reference
    struct platform_thread *thread;
    struct waiter *next;
};

static struct platform_mutex waiters_lock = PLATFORM_MUTEX_INIT;
static struct waiter *waiters;

static void wait_for_stop(void *arg) {
    struct waiter *w = arg;
    (void)WaitForSingleObject(w->event, INFINITE);
    netclient_cancel_cancel(w->cancel);
}

#ifdef AMMON_TEST
// The test build's leak list counts each waiter, which the program keeps: at exit each is ended,
// its event set (it is the program's own), and given back.
static void end_waiters(void) {
    platform_mutex_lock(&waiters_lock);
    struct waiter *w = waiters;
    waiters = nullptr;
    platform_mutex_unlock(&waiters_lock);
    while (w != nullptr) {
        struct waiter *next = w->next;
        (void)SetEvent(w->event);
        platform_thread_join(w->thread);
        netclient_cancel_unref(w->cancel);
        (void)CloseHandle(w->event);
        ALLOC_DROP(alloc_heap(), w, 1);
        w = next;
    }
}
#endif

enum status alertstate_stop_requested(str socket, struct netclient_cancel **out, struct error *err) {
    *out = nullptr;
    struct wide name;
    if (name_of(socket, &name, err) != status_ok) {
        return status_failed;
    }
    // Manual reset, not set: as the Go's CreateEvent(nil, 1, 0, name).
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, name.w);
    DWORD code = GetLastError();
    name_drop(&name);
    if (h == nullptr) {
        os_error(err, code);
        return status_failed;
    }
    // A set left from an earlier listener is cleared.
    if (!ResetEvent(h)) {
        os_error(err, GetLastError());
        (void)CloseHandle(h);
        return status_failed;
    }
    struct netclient_cancel *cancel = netclient_cancel_new();
    struct waiter *w = ALLOC(alloc_heap(), struct waiter, 1);
    *w = (struct waiter){.event = h, .cancel = netclient_cancel_ref(cancel)};
    // Held while the thread starts, so end_waiters never meets a waiter without its thread.
    platform_mutex_lock(&waiters_lock);
    if (platform_thread_start(wait_for_stop, w, 0, "alertstate-stop", &w->thread, err) != status_ok) {
        platform_mutex_unlock(&waiters_lock);
        netclient_cancel_unref(w->cancel);
        netclient_cancel_unref(cancel);
        (void)CloseHandle(h);
        ALLOC_DROP(alloc_heap(), w, 1);
        return status_failed;
    }
#ifdef AMMON_TEST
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
    struct wide name;
    if (name_of(socket, &name, err) != status_ok) {
        return status_failed;
    }
    HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, name.w);
    DWORD code = GetLastError();
    name_drop(&name);
    if (h == nullptr) {
        if (code == ERROR_FILE_NOT_FOUND) {
            return status_ok;
        }
        os_error(err, code);
        return status_failed;
    }
    BOOL set = SetEvent(h);
    code = GetLastError();
    (void)CloseHandle(h);
    if (!set) {
        os_error(err, code);
        return status_failed;
    }
    *sent = true;
    return status_ok;
}

#else

enum status alertstate_stop_requested(str socket, struct netclient_cancel **out, struct error *err) {
    (void)socket;
    *out = nullptr;
    error_set(err, "the alerts listener requires Windows");
    return status_failed;
}

enum status alertstate_request_stop(str socket, bool *sent, struct error *err) {
    (void)socket;
    *sent = false;
    error_set(err, "the alerts listener requires Windows");
    return status_failed;
}

#endif
