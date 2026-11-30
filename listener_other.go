//go:build !windows

package alertstate

import (
	"context"
	"errors"
)

var errListenerWindows = errors.New("the alerts listener requires Windows")

func StopRequested(string) (context.Context, error) { return nil, errListenerWindows }
func RequestStop(string) (bool, error)              { return false, errListenerWindows }
