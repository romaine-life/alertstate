//! The alerts listener's stop event (Go's listener_windows.go and listener_other.go): the
//! listener makes a named event and ends when it is set; home-sync sets it to ask the
//! listener to exit (TMUX-101). The event is the Go's, by the same name, so a Go listener
//! stops for a Rust home-sync and a Rust listener for a Go one.

use netclient::Cancel;

use crate::model::Error;

#[cfg(windows)]
mod imp {
    use std::io;

    use netclient::Cancel;
    use windows_sys::Win32::Foundation::{CloseHandle, ERROR_FILE_NOT_FOUND, HANDLE};
    use windows_sys::Win32::System::Threading::{
        CreateEventW, EVENT_MODIFY_STATE, INFINITE, OpenEventW, ResetEvent, SetEvent,
        WaitForSingleObject,
    };

    use crate::model::{Error, listener_stop};

    fn last_error() -> Error {
        Error(goos::os_text(&io::Error::last_os_error()))
    }

    /// The event's name as Windows takes it; a NUL in it is Go's `syscall.EINVAL`.
    fn wide(socket: &str) -> Result<Vec<u16>, Error> {
        let name = listener_stop(socket);
        if name.contains('\0') {
            return Err(Error("invalid argument".into()));
        }
        Ok(name.encode_utf16().chain([0]).collect())
    }

    /// The handle, moved to the thread that waits on it.
    struct Event(HANDLE);
    unsafe impl Send for Event {}

    pub fn stop_requested(socket: &str) -> Result<Cancel, Error> {
        let name = wide(socket)?;
        // Manual reset, not set: as the Go's CreateEvent(nil, 1, 0, name).
        let h = unsafe { CreateEventW(std::ptr::null(), 1, 0, name.as_ptr()) };
        if h.is_null() {
            return Err(last_error());
        }
        if unsafe { ResetEvent(h) } == 0 {
            let err = last_error();
            unsafe { CloseHandle(h) };
            return Err(err);
        }
        let cancel = Cancel::new();
        let ended = cancel.clone();
        let event = Event(h);
        // The handle stays open for the program's life, as the Go's does, so the event
        // exists as long as the listener runs.
        std::thread::spawn(move || {
            let event = event;
            unsafe { WaitForSingleObject(event.0, INFINITE) };
            ended.cancel();
        });
        Ok(cancel)
    }

    pub fn request_stop(socket: &str) -> Result<bool, Error> {
        let name = wide(socket)?;
        let h = unsafe { OpenEventW(EVENT_MODIFY_STATE, 0, name.as_ptr()) };
        if h.is_null() {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(ERROR_FILE_NOT_FOUND as i32) {
                return Ok(false);
            }
            return Err(Error(goos::os_text(&err)));
        }
        let set = unsafe { SetEvent(h) };
        let result = if set == 0 {
            Err(last_error())
        } else {
            Ok(true)
        };
        unsafe { CloseHandle(h) };
        result
    }
}

#[cfg(not(windows))]
mod imp {
    use netclient::Cancel;

    use crate::model::Error;

    fn windows_only() -> Error {
        Error("the alerts listener requires Windows".into())
    }

    pub fn stop_requested(_: &str) -> Result<Cancel, Error> {
        Err(windows_only())
    }

    pub fn request_stop(_: &str) -> Result<bool, Error> {
        Err(windows_only())
    }
}

/// Go's `StopRequested`: makes the listener's stop event for `socket` and returns a
/// [`Cancel`] that ends when [`request_stop`] sets it. Only the holder of
/// [`listener_lock`](crate::listener_lock) calls it, so a set left from an earlier listener
/// is cleared. Windows only, as the Go's.
pub fn stop_requested(socket: &str) -> Result<Cancel, Error> {
    imp::stop_requested(socket)
}

/// Go's `RequestStop`: asks the listener for `socket` to exit. `false` when no listener has a
/// stop event: none runs, or one older than TMUX-101 does. Where the Go answers `true` with
/// the error of a failed set, this answers the error.
pub fn request_stop(socket: &str) -> Result<bool, Error> {
    imp::request_stop(socket)
}
