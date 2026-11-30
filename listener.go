package alertstate

import "strings"

// ListenerLock names the mutex that keeps one alerts listener per at server, and
// ListenerStop the event home-sync sets to ask that listener to exit (TMUX-101).
func ListenerLock(socket string) string { return `Local\at-alerts-` + objectName(socket) }
func ListenerStop(socket string) string { return `Local\at-alerts-stop-` + objectName(socket) }

func objectName(socket string) string {
	return strings.NewReplacer(`\`, "_", "/", "_", ":", "_").Replace(socket)
}
