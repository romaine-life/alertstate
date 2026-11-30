package alertstate

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
)

func snapshot(rev int64, issues ...Issue) Message {
	return Message{Schema: Schema, Kind: "snapshot", Source: "test", Revision: rev, Observed: rev, Issues: append([]Issue{}, issues...)}
}
func TestCurrentIsAuthoritativeAndDoesNotExpire(t *testing.T) {
	now := time.Now()
	s := New(now)
	i := Issue{Key: "light/1", Title: "Light is down", Severity: "warning", Since: now.UnixMilli()}
	if !s.ApplyBatch([]Message{snapshot(now.UnixMilli(), i)}, "1", now) {
		t.Fatal("new issue needs attention")
	}
	s.ApplyBatch([]Message{snapshot(now.Add(time.Minute).UnixMilli(), i)}, "2", now)
	if s.Attention != 1 {
		t.Fatal("repeat snapshot rang again")
	}
	s.trim(now.Add(90 * 24 * time.Hour))
	if len(s.Sources["test"].Issues) != 1 {
		t.Fatal("active condition expired")
	}
	s.ApplyBatch([]Message{snapshot(now.Add(2 * time.Minute).UnixMilli())}, "3", now)
	if len(s.Sources["test"].Issues) != 0 || len(s.History) != 1 || s.Attention != 1 {
		t.Fatal("recovery must only resolve")
	}
	s.ApplyBatch([]Message{snapshot(now.UnixMilli(), i)}, "4", now)
	if len(s.Sources["test"].Issues) != 0 {
		t.Fatal("old snapshot resurrected a condition")
	}
}
func TestReplayDoesNotReopenResolvedIssues(t *testing.T) {
	now := time.UnixMilli(10)
	s := New(now)
	i := Issue{Key: "x", Title: "Down", Severity: "critical", Since: 1}
	if s.ApplyBatch([]Message{snapshot(2, i), snapshot(3)}, "last", now) || s.Attention != 0 || len(s.History) != 1 {
		t.Fatal("backlog must be folded before attention")
	}
	s.ApplyBatch([]Message{snapshot(4, i)}, "4", now)
	h := Incident{"test", i, 5}
	s.ApplyBatch([]Message{{Schema: Schema, Kind: "resolved", Source: "test", Revision: 5, Observed: 5, Incident: &h}}, "5", now)
	if len(s.Sources["test"].Issues) != 1 {
		t.Fatal("history is not authority to clear current state")
	}
}
func TestIncompleteSnapshotCannotClearConditions(t *testing.T) {
	for _, issues := range []string{"", "null"} {
		data := `{"schema":"at.alerts/v1","kind":"snapshot","source":"test","revision":1,"observed":1`
		if issues != "" {
			data += `,"issues":` + issues
		}
		data += "}"
		if _, err := Decode([]byte(data)); err == nil {
			t.Fatal("missing or null set accepted")
		}
	}
	good, _ := json.Marshal(snapshot(1))
	if _, err := Decode(good); err != nil {
		t.Fatal(err)
	}
}
func TestMissingMonitoringNeverClearsLastKnownIssues(t *testing.T) {
	now := time.Now()
	s := New(now.Add(-time.Hour))
	c := Catalog{Sources: []SourceSpec{{ID: "test", Name: "Test monitor", MaxAge: 60}}}
	s.Reconcile(c, true, 0, "", now)
	if len(s.Local) != 1 {
		t.Fatal("stale source hidden")
	}
	s.Reconcile(c, false, now.UnixMilli(), "offline", now.Add(6*time.Minute))
	if len(s.Local) != 2 || len(s.History) != 0 {
		t.Fatal("transport loss resolved an unknown source")
	}
	s.ApplyBatch([]Message{snapshot(now.Add(7 * time.Minute).UnixMilli())}, "x", now)
	s.Reconcile(c, true, 0, "", now.Add(7*time.Minute))
	if len(s.Local) != 0 || len(s.History) != 2 {
		t.Fatal("recovery did not resolve monitoring issues")
	}
}
func TestPublisherSendsLatestStateBeforeHistoryAfterRestart(t *testing.T) {
	dir := t.TempDir()
	token := filepath.Join(dir, "token")
	os.WriteFile(token, []byte("private"), 0600)
	unavailable := true
	var received []Message
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("Authorization") != "Bearer private" {
			t.Error("missing authentication")
		}
		if unavailable {
			w.WriteHeader(503)
			return
		}
		var body struct{ Topic, Message string }
		if err := json.NewDecoder(r.Body).Decode(&body); err != nil {
			t.Error(err)
		}
		m, err := Decode([]byte(body.Message))
		if err != nil {
			t.Error(err)
		}
		received = append(received, m)
	}))
	defer srv.Close()
	now := time.Now()
	p := Publisher{File: filepath.Join(dir, "published.json"), Source: "test", URL: srv.URL, TokenFile: token, Now: func() time.Time { return now }, Client: netclient.New(netclient.Options{NoRetry: true})}
	issue := Issue{Key: "x", Title: "Down", Severity: "warning"}
	if err := p.Publish(context.Background(), []Issue{issue}); err == nil {
		t.Fatal("outage succeeded")
	}
	now = now.Add(time.Minute)
	if err := p.Publish(context.Background(), []Issue{issue}); err == nil {
		t.Fatal("outage succeeded")
	}
	unavailable = false
	now = now.Add(time.Minute)
	// A new publisher models process restart and recovery before delivery.
	p = Publisher{File: p.File, Source: p.Source, URL: p.URL, TokenFile: token, Now: func() time.Time { return now }, Client: p.Client}
	if err := p.Publish(context.Background(), nil); err != nil {
		t.Fatal(err)
	}
	if len(received) != 2 || received[0].Kind != "snapshot" || len(received[0].Issues) != 0 || received[1].Kind != "resolved" {
		t.Fatalf("obsolete current state replayed: %+v", received)
	}
	if received[1].Incident.Resolved-received[1].Incident.Issue.Since != 2*time.Minute.Milliseconds() {
		t.Fatal("occurrence time reset on repeat")
	}
	if err := p.Publish(context.Background(), nil); err != nil {
		t.Fatal(err)
	}
	if len(received) != 3 {
		t.Fatal("acknowledged incident repeated")
	}
}
func TestCorruptDurableStateIsVisible(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.json")
	os.WriteFile(path, []byte("{}"), 0600)
	if _, err := Read(path, time.Now()); err == nil {
		t.Fatal("corrupt store treated as healthy")
	}
}
