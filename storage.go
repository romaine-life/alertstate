package alertstate

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"time"
)

// Read and Atomic go through os.Root because on Windows it opens files with
// FILE_SHARE_DELETE and renames with POSIX semantics, so the listener can replace
// current.json while a viewer has it open. os.ReadFile and os.Rename can't: the
// listener's rename failed with "Access is denied" and stopped it (AHT-219).
func Read(path string, now time.Time) (*State, error) {
	b, err := readShared(path)
	if errors.Is(err, os.ErrNotExist) {
		return New(now), nil
	}
	if err != nil {
		return nil, err
	}
	var s State
	if err = json.Unmarshal(b, &s); err != nil {
		return nil, fmt.Errorf("read current alert state: %w", err)
	}
	if s.Version != 1 || s.Sources == nil || s.History == nil || s.Local == nil || s.Cursor == "" {
		return nil, fmt.Errorf("invalid current alert state file")
	}
	for source, st := range s.Sources {
		b, _ := json.Marshal(Message{Schema: Schema, Kind: "snapshot", Source: source, Revision: st.Revision, Observed: st.Observed, Issues: st.Issues})
		if _, err := Decode(b); err != nil {
			return nil, fmt.Errorf("invalid saved source %s: %w", source, err)
		}
	}
	for id, h := range s.History {
		b, _ := json.Marshal(Message{Schema: Schema, Kind: "resolved", Source: h.Source, Revision: 1, Observed: h.Resolved, Incident: &h})
		if _, err := Decode(b); err != nil || id != h.ID() {
			return nil, fmt.Errorf("invalid saved incident %s", id)
		}
	}
	s.trim(now)
	return &s, nil
}
func Save(path string, v any) error {
	b, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return Atomic(path, b)
}
func Atomic(path string, b []byte) error {
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		return err
	}
	f, err := os.CreateTemp(filepath.Dir(path), ".alert-state-*")
	if err != nil {
		return err
	}
	name := f.Name()
	defer os.Remove(name)
	if _, err = f.Write(b); err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	root, err := os.OpenRoot(filepath.Dir(path))
	if err != nil {
		return err
	}
	defer root.Close()
	return root.Rename(filepath.Base(name), filepath.Base(path))
}
func readShared(path string) ([]byte, error) {
	root, err := os.OpenRoot(filepath.Dir(path))
	if err != nil {
		return nil, err
	}
	defer root.Close()
	return root.ReadFile(filepath.Base(path))
}
func ReadCatalog(path string) (Catalog, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return Catalog{}, fmt.Errorf("alert source configuration: %w", err)
	}
	return ParseCatalog(b)
}

// ParseCatalog is ReadCatalog for a file already read, as home-sync reads the NAS's
// through netfs.
func ParseCatalog(b []byte) (Catalog, error) {
	var c Catalog
	if err := json.Unmarshal(b, &c); err != nil {
		return c, err
	}
	ids := map[string]bool{}
	if len(c.Sources) == 0 {
		return c, fmt.Errorf("no alert sources are configured")
	}
	for _, s := range c.Sources {
		if s.ID == "" || s.Name == "" || s.MaxAge < 0 || ids[s.ID] {
			return c, fmt.Errorf("invalid alert source configuration")
		}
		ids[s.ID] = true
	}
	return c, nil
}
