//go:build windows

package alertstate

import (
	"context"
	"errors"

	"golang.org/x/sys/windows"
)

// StopRequested makes the listener's stop event and returns a context that ends
// when RequestStop sets it. Only the holder of ListenerLock calls it, so a set
// left from an earlier listener is cleared.
func StopRequested(socket string) (context.Context, error) {
	p, err := windows.UTF16PtrFromString(ListenerStop(socket))
	if err != nil {
		return nil, err
	}
	h, err := windows.CreateEvent(nil, 1, 0, p)
	if h == 0 {
		return nil, err
	}
	if err := windows.ResetEvent(h); err != nil {
		windows.CloseHandle(h)
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		windows.WaitForSingleObject(h, windows.INFINITE)
		cancel()
	}()
	return ctx, nil
}

// RequestStop asks the listener for socket to exit. It reports false when no
// listener has a stop event: none runs, or one older than TMUX-101 does.
func RequestStop(socket string) (bool, error) {
	p, err := windows.UTF16PtrFromString(ListenerStop(socket))
	if err != nil {
		return false, err
	}
	h, err := windows.OpenEvent(windows.EVENT_MODIFY_STATE, false, p)
	if errors.Is(err, windows.ERROR_FILE_NOT_FOUND) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	defer windows.CloseHandle(h)
	return true, windows.SetEvent(h)
}
