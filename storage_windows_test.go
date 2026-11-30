package alertstate

import (
	"os"
	"path/filepath"
	"testing"
)

// A viewer holding current.json open must not stop the listener replacing it
// (AHT-219): with os.ReadFile and os.Rename the replace failed "Access is denied".
func TestAtomicReplacesFileAViewerHasOpen(t *testing.T) {
	path := filepath.Join(t.TempDir(), "current.json")
	if err := Atomic(path, []byte("old")); err != nil {
		t.Fatal(err)
	}
	root, err := os.OpenRoot(filepath.Dir(path))
	if err != nil {
		t.Fatal(err)
	}
	defer root.Close()
	viewer, err := root.Open(filepath.Base(path)) // how readShared opens it
	if err != nil {
		t.Fatal(err)
	}
	defer viewer.Close()
	if err := Atomic(path, []byte("new")); err != nil {
		t.Fatalf("replace while a viewer reads: %v", err)
	}
	b, err := readShared(path)
	if err != nil || string(b) != "new" {
		t.Fatalf("read after replace = %q, %v", b, err)
	}
}
