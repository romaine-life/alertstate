package alertstate

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"
)

// TestCompare writes the Go package's answers over generated inputs into
// $CMP_DIR/go-model.json, for the Rust crate to be checked against (rust/src/compare.rs):
// Decode over message texts; sequences of ApplyBatch and Reconcile with the state after
// each; HouseCatalog, ParseCatalog, Text and the listener's names. Without CMP_DIR it does
// nothing. README.md, Testing.
func TestCompare(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" {
		t.Skip("CMP_DIR not set")
	}
	r := rand.New(rand.NewPCG(91, 52))
	type step struct {
		Op        string            `json:"op"` // apply or reconcile
		Messages  []Message         `json:"messages,omitempty"`
		Cursor    string            `json:"cursor,omitempty"`
		Catalog   *Catalog          `json:"catalog,omitempty"`
		Connected bool              `json:"connected,omitempty"`
		DownSince int64             `json:"downSince,omitempty"`
		Detail    string            `json:"detail,omitempty"`
		Problems  map[string]string `json:"problems,omitempty"`
		Now       int64             `json:"now"` // Unix milliseconds
		Changed   bool              `json:"changed"`
		State     string            `json:"state"`
	}
	type sequence struct {
		Created int64  `json:"created"`
		Steps   []step `json:"steps"`
	}
	type single struct {
		Op  string `json:"op"`
		In  string `json:"in"`
		Out string `json:"out"`
	}
	stateText := func(s *State) string {
		b, _ := json.Marshal(s)
		if len(b) > 64*1024 {
			h := sha256.Sum256(b)
			return "sha256:" + hex.EncodeToString(h[:])
		}
		return string(b)
	}
	words := []string{"", "", "x", "light/1", "Down", " padded  text ", "tab\there", "line\nbreak", "\x1b[31mred\x1b[0m", "é日本", "\u0085nel", "a\u00a0b", "\u3000", "<b>&amp;</b>"}
	word := func() string { return words[r.IntN(len(words))] }
	sources := []string{"test", "homesvc/nas", "home-sync/nelsonpc", "event-logs/treadmill", "alerts/upstairspc", "lights/hubitat", " bad", ""}
	keys := []string{"a", "b", "c", "light/1", "disk", ""}
	severities := []string{"warning", "critical", "", "info"}
	base := int64(1764000000000)
	issue := func() Issue {
		return Issue{Key: keys[r.IntN(len(keys))], Title: []string{"Down", "Slow", "", " t\tt "}[r.IntN(4)], Detail: word(), Severity: severities[r.IntN(len(severities))], Since: base + r.Int64N(4)*60000 - int64(r.IntN(2)), URL: word()}
	}
	message := func(now int64) Message {
		m := Message{Schema: Schema, Kind: "snapshot", Source: sources[r.IntN(len(sources))], Revision: now - r.Int64N(5)*60000, Observed: now - r.Int64N(3)*1000}
		if r.IntN(8) == 0 {
			m.Schema = "at.alerts/v2"
		}
		if r.IntN(4) == 0 {
			m.ExpectBy = now + (r.Int64N(5)-2)*600000
		}
		switch r.IntN(6) {
		case 0:
			m.Kind = "resolved"
			i := issue()
			m.Incident = &Incident{Source: m.Source, Issue: i, Resolved: i.Since + r.Int64N(10)*60000 - 1}
			if r.IntN(5) == 0 {
				m.Incident.Source = "other"
			}
		default:
			if r.IntN(10) != 0 {
				m.Issues = []Issue{}
			}
			for j := 0; j < r.IntN(4); j++ {
				m.Issues = append(m.Issues, issue())
			}
		}
		return m
	}
	catalogs := []Catalog{
		HouseCatalog(map[string]Source{"home-sync/nelsonpc": {}, "event-logs/treadmill": {}, "alerts/upstairspc": {}}),
		{Sources: []SourceSpec{{ID: "test", Name: "Test monitor", MaxAge: 60}}},
		{Sources: []SourceSpec{{ID: "test", Name: "Test", MaxAge: 0}, {ID: "home-sync/nelsonpc", Name: "Home sync · nelsonpc"}}},
		{},
	}

	var sequences []sequence
	for n := 0; n < 600; n++ {
		now := base + r.Int64N(10)*60000
		s := New(time.UnixMilli(now))
		seq := sequence{Created: now}
		for k := 0; k < 1+r.IntN(12); k++ {
			now += r.Int64N(40) * 60000
			if r.IntN(10) == 0 {
				now += 31 * 24 * 3600 * 1000
			}
			st := step{Now: now}
			if r.IntN(3) == 0 {
				st.Op = "reconcile"
				c := catalogs[r.IntN(len(catalogs))]
				st.Catalog = &c
				st.Connected = r.IntN(2) == 0
				if r.IntN(2) == 0 {
					st.DownSince = now - r.Int64N(10)*60000
				}
				st.Detail = word()
				// The listener sets the state's problems before it reconciles; the step
				// carries them as they stand.
				if r.IntN(4) == 0 {
					s.Problems = map[string]string{keys[r.IntN(len(keys))]: word()}
				} else if r.IntN(3) == 0 {
					s.Problems = nil
				}
				st.Problems = s.Problems
				st.Changed = s.Reconcile(c, st.Connected, st.DownSince, st.Detail, time.UnixMilli(now))
			} else {
				st.Op = "apply"
				for j := 0; j < 1+r.IntN(4); j++ {
					// What the listener applies is what Decode accepted.
					b, _ := json.Marshal(message(now))
					if m, err := Decode(b); err == nil {
						st.Messages = append(st.Messages, m)
					}
				}
				st.Cursor = []string{"", "all", strconv.Itoa(k)}[r.IntN(3)]
				st.Changed = s.ApplyBatch(st.Messages, st.Cursor, time.UnixMilli(now))
			}
			st.State = stateText(s)
			seq.Steps = append(seq.Steps, st)
		}
		sequences = append(sequences, seq)
	}
	// One past MaxHistory, so trim keeps the newest by its order.
	{
		now := base + 40*24*3600*1000
		s := New(time.UnixMilli(base))
		var ms []Message
		for i := 0; i < MaxHistory+500; i++ {
			iss := Issue{Key: fmt.Sprint("k", i), Title: "Down", Severity: "warning", Since: base}
			ms = append(ms, Message{Schema: Schema, Kind: "resolved", Source: "test", Revision: 1, Observed: 1, Incident: &Incident{Source: "test", Issue: iss, Resolved: base + 15*24*3600*1000 + int64(i%300)*1000}})
		}
		st := step{Op: "apply", Messages: ms, Cursor: "big", Now: now}
		st.Changed = s.ApplyBatch(ms, "big", time.UnixMilli(now))
		st.State = stateText(s)
		sequences = append(sequences, sequence{Created: base, Steps: []step{st}})
	}

	var singles []single
	add := func(op, in, out string) { singles = append(singles, single{op, in, out}) }
	answer := func(v any, err error) string {
		if err != nil {
			return "error: " + err.Error()
		}
		b, _ := json.Marshal(v)
		return string(b)
	}
	texts := []string{`{}`, `null`, `[]`, `{"schema":"at.alerts/v1"}`, `{"schema":"at.alerts/v1","kind":"snapshot","source":"s","revision":1,"observed":1,"issues":"x"}`,
		`{"schema":"at.alerts/v1","kind":"snapshot","source":"s","revision":"1"}`, `{"kind":"other","schema":"at.alerts/v1","source":"s","revision":1,"observed":1}`,
		`{"kind":"snap\u00e9","schema":"at.alerts/v1","source":"s","revision":1,"observed":1}`, `not json`, ``}
	for i := 0; i < 4000; i++ {
		var b []byte
		if r.IntN(8) == 0 {
			b = []byte(texts[r.IntN(len(texts))])
		} else {
			b, _ = json.Marshal(message(base + r.Int64N(100)*60000))
			if r.IntN(10) == 0 {
				b = b[:r.IntN(len(b))]
			}
		}
		add("decode", string(b), answer(Decode(b)))
	}
	big := `{"schema":"at.alerts/v1","kind":"snapshot","source":"s","revision":1,"observed":1,"issues":[` + `{"key":"k","title":"t","severity":"warning","since":1,"detail":"` + string(make([]byte, MaxMessage)) + `"}]}`
	add("decode", big, answer(Decode([]byte(big))))
	many := `{"schema":"at.alerts/v1","kind":"snapshot","source":"s","revision":1,"observed":1,"issues":[`
	for i := 0; i < 1025; i++ {
		if i > 0 {
			many += ","
		}
		many += fmt.Sprintf(`{"key":"k%d","title":"t","since":1}`, i)
	}
	many += "]}"
	add("decode", many, answer(Decode([]byte(many))))
	src150 := `{"schema":"at.alerts/v1","kind":"snapshot","source":"` + string(make([]byte, 0)) + fmt.Sprintf("%0150d", 0) + `","revision":1,"observed":1,"issues":[]}`
	add("decode", src150, answer(Decode([]byte(src150))))
	add("decode", src150[:len(src150)-1]+`,"source":"`+fmt.Sprintf("%0151d", 0)+`"}`, answer(Decode([]byte(src150[:len(src150)-1]+`,"source":"`+fmt.Sprintf("%0151d", 0)+`"}`))))

	for i := 0; i < 500; i++ {
		seen := map[string]Source{}
		var ids []string
		for j := 0; j < r.IntN(6); j++ {
			id := []string{"home-sync", "event-logs", "alerts", "lights", "at-update", ""}[r.IntN(6)] + []string{"/", "/", "", "//"}[r.IntN(4)] + []string{"nelsonpc", "treadmill", "a/b", "", "Upstairs PC", "é"}[r.IntN(6)]
			seen[id] = Source{}
			ids = append(ids, id)
		}
		in, _ := json.Marshal(ids)
		add("house_catalog", string(in), answer(HouseCatalog(seen), nil))
	}
	catalogTexts := []string{`{}`, `{"sources":[]}`, `{"sources":null}`, `{"sources":[{"id":"a","name":"A"}]}`, `{"sources":[{"id":"a","name":"A"},{"id":"a","name":"B"}]}`,
		`{"sources":[{"id":"","name":"A"}]}`, `{"sources":[{"id":"a","name":""}]}`, `{"sources":[{"id":"a","name":"A","max_age_seconds":-1}]}`, `{"sources":[{"id":"a","name":"A","max_age_seconds":1.5}]}`,
		`{"sources":[{"ID":"a","NAME":"A","Max_Age_Seconds":60}]}`, `{"sources":"x"}`, `[`, `{"sources":[{"id":"a","name":"A","max_age_seconds":60},{"id":"b","name":"B","max_age_seconds":0}]}`}
	for _, c := range catalogTexts {
		add("parse_catalog", c, answer(ParseCatalog([]byte(c))))
	}
	for i := 0; i < 2000; i++ {
		s := word() + word() + string(rune(r.IntN(0x3000)))
		add("text", s, Text(s))
	}
	for _, socket := range []string{`\\.\pipe\at`, "/tmp/tmux-1000/at", "C:\\Users\\Nelson\\at", "a:b/c\\d", "", "é"} {
		add("listener_lock", socket, ListenerLock(socket))
		add("listener_stop", socket, ListenerStop(socket))
	}

	b, _ := json.Marshal(map[string]any{"sequences": sequences, "singles": singles})
	if err := os.WriteFile(filepath.Join(dir, "go-model.json"), b, 0o644); err != nil {
		t.Fatal(err)
	}
	steps := 0
	for _, s := range sequences {
		steps += len(s.Steps)
	}
	t.Logf("%d sequences, %d steps, %d single answers", len(sequences), steps, len(singles))
}
