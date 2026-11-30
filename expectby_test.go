package alertstate

import (
	"encoding/json"
	"strings"
	"testing"
	"time"
)

func TestASourceThatPassesItsExpectByIsReported(t *testing.T) {
	now := time.Date(2026, 11, 4, 22, 0, 0, 0, time.UTC)
	c := Catalog{Sources: []SourceSpec{{ID: "home-sync/treadmill", Name: "Home sync · treadmill"}}}
	s := New(now)
	dark := Message{Schema: Schema, Kind: "snapshot", Source: "home-sync/treadmill", Revision: 1, Observed: now.UnixMilli(), ExpectBy: now.Add(20 * time.Minute).UnixMilli(), Issues: []Issue{}}
	s.ApplyBatch([]Message{dark}, "1", now)

	if s.Reconcile(c, true, 0, "", now.Add(19*time.Minute)) {
		t.Fatal("reported before its time")
	}
	late := now.Add(21 * time.Minute)
	if !s.Reconcile(c, true, 0, "", late) {
		t.Fatal("no attention for a source that did not come back")
	}
	if i, ok := s.Local["source/home-sync/treadmill"]; !ok || !strings.Contains(i.Title, "has not reported back") {
		t.Fatalf("%+v", s.Local)
	}

	back := Message{Schema: Schema, Kind: "snapshot", Source: "home-sync/treadmill", Revision: 2, Observed: late.UnixMilli(), Issues: []Issue{}}
	s.ApplyBatch([]Message{back}, "2", late)
	s.Reconcile(c, true, 0, "", late.Add(time.Minute))
	if len(s.Local) != 0 {
		t.Fatalf("still reported after it came back: %+v", s.Local)
	}
}

func TestAMessageWithoutExpectByDecodes(t *testing.T) {
	b, _ := json.Marshal(Message{Schema: Schema, Kind: "snapshot", Source: "a", Revision: 1, Observed: 1, Issues: []Issue{}})
	if strings.Contains(string(b), "expectBy") {
		t.Fatalf("written when unset: %s", b)
	}
	if _, err := Decode(b); err != nil {
		t.Fatal(err)
	}
}
