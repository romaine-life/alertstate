// Package alertstate defines current conditions independently of notification history.
// It is public, as feed is, so a program outside at-home-tools can publish its own
// conditions to the alerts app: at-update reports a failed install here (AHT-231).
package alertstate

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"slices"
	"strings"
	"time"
	"unicode"
)

const Schema = "at.alerts/v1"
const MaxHistory = 10000
const KeepDays = 30
const MaxMessage = 256 * 1024

type Issue struct {
	Key      string `json:"key"`
	Title    string `json:"title"`
	Detail   string `json:"detail,omitempty"`
	Severity string `json:"severity"`
	Since    int64  `json:"since"` // Unix milliseconds; identifies an occurrence of the condition.
	URL      string `json:"url,omitempty"`
}
type Incident struct {
	Source   string `json:"source"`
	Issue    Issue  `json:"issue"`
	Resolved int64  `json:"resolved"`
}

func (i Incident) ID() string { return ID(i.Source, i.Issue) }
func ID(source string, i Issue) string {
	h := sha256.Sum256([]byte(fmt.Sprintf("%s\n%s\n%d", source, i.Key, i.Since)))
	return hex.EncodeToString(h[:16])
}

type Message struct {
	Schema   string `json:"schema"`
	Kind     string `json:"kind"`
	Source   string `json:"source"`
	Revision int64  `json:"revision"`
	Observed int64  `json:"observed"`
	// ExpectBy, in Unix milliseconds, is when a job source going dark says to hear
	// from it again. Passing it with no newer snapshot is a monitoring issue.
	ExpectBy int64     `json:"expectBy,omitempty"`
	Issues   []Issue   `json:"issues"`
	Incident *Incident `json:"incident,omitempty"`
}
type SourceSpec struct {
	ID     string `json:"id"`
	Name   string `json:"name"`
	MaxAge int64  `json:"max_age_seconds"` // Zero means the result of a job, not an always-on monitor.
}
type Catalog struct {
	Sources []SourceSpec `json:"sources"`
}
type Source struct {
	Revision int64   `json:"revision"`
	Observed int64   `json:"observed"`
	ExpectBy int64   `json:"expectBy,omitempty"`
	Issues   []Issue `json:"issues"`
}
type State struct {
	Version   int                 `json:"version"`
	Created   int64               `json:"created"`
	Cursor    string              `json:"cursor"`
	Sources   map[string]Source   `json:"sources"`
	History   map[string]Incident `json:"history"`
	Local     map[string]Issue    `json:"local"`
	Problems  map[string]string   `json:"problems,omitempty"`
	Attention uint64              `json:"attention"`
}

func New(now time.Time) *State {
	return &State{Version: 1, Created: now.UnixMilli(), Cursor: "all", Sources: map[string]Source{}, History: map[string]Incident{}, Local: map[string]Issue{}}
}
func Text(s string) string {
	s = strings.Map(func(r rune) rune {
		if unicode.IsControl(r) {
			return ' '
		}
		return r
	}, s)
	return strings.Join(strings.Fields(s), " ")
}
func Rank(s string) int {
	if s == "critical" {
		return 2
	}
	return 1
}
func (i Issue) clean() Issue {
	i.Key = Text(i.Key)
	i.Title = Text(i.Title)
	i.Detail = Text(i.Detail)
	i.URL = Text(i.URL)
	if i.Severity == "" {
		i.Severity = "warning"
	}
	return i
}
func Decode(b []byte) (Message, error) {
	var m Message
	if len(b) > MaxMessage {
		return m, fmt.Errorf("alert state exceeds %d bytes", MaxMessage)
	}
	if err := json.Unmarshal(b, &m); err != nil {
		return m, err
	}
	if m.Schema != Schema || Text(m.Source) != m.Source || m.Source == "" || len(m.Source) > 150 || m.Revision < 1 || m.Observed < 1 {
		return m, fmt.Errorf("alert source sent an invalid state envelope")
	}
	valid := func(i Issue) bool {
		return i.Key != "" && i.Title != "" && i.Since > 0 && (i.Severity == "warning" || i.Severity == "critical")
	}
	switch m.Kind {
	case "snapshot":
		if m.Issues == nil {
			return m, fmt.Errorf("a complete snapshot requires an explicit issues array")
		}
		if len(m.Issues) > 1024 {
			return m, fmt.Errorf("too many current conditions")
		}
		keys := map[string]bool{}
		for n, i := range m.Issues {
			i = i.clean()
			if !valid(i) || keys[i.Key] {
				return m, fmt.Errorf("invalid or duplicate condition key")
			}
			keys[i.Key] = true
			m.Issues[n] = i
		}
	case "resolved":
		if m.Incident == nil || m.Incident.Source != m.Source {
			return m, fmt.Errorf("invalid resolved incident")
		}
		m.Incident.Issue = m.Incident.Issue.clean()
		if !valid(m.Incident.Issue) || m.Incident.Resolved < m.Incident.Issue.Since {
			return m, fmt.Errorf("invalid incident times")
		}
	default:
		return m, fmt.Errorf("unknown alert state kind %q", m.Kind)
	}
	return m, nil
}
func (s *State) apply(m Message, now time.Time) {
	if m.Kind == "resolved" {
		s.History[m.Incident.ID()] = *m.Incident
		return
	}
	previous := s.Sources[m.Source]
	if previous.Revision >= m.Revision {
		return
	}
	next := map[string]bool{}
	for _, i := range m.Issues {
		next[ID(m.Source, i)] = true
	}
	for _, i := range previous.Issues {
		if !next[ID(m.Source, i)] {
			h := Incident{m.Source, i, m.Observed}
			if _, exists := s.History[h.ID()]; !exists {
				s.History[h.ID()] = h
			}
		}
	}
	s.Sources[m.Source] = Source{m.Revision, m.Observed, m.ExpectBy, m.Issues}
	s.trim(now)
}
func (s *State) activeMap() map[string]Issue {
	out := map[string]Issue{}
	for source, st := range s.Sources {
		for _, i := range st.Issues {
			out[ID(source, i)] = i
		}
	}
	for key, i := range s.Local {
		out["local/"+key] = i
	}
	return out
}

// ApplyBatch catches up completely before deciding attention. An old failure
// followed by its recovery in the replay never reopens the alerts window.
func (s *State) ApplyBatch(messages []Message, cursor string, now time.Time) bool {
	before := s.activeMap()
	for _, m := range messages {
		s.apply(m, now)
	}
	if cursor != "" {
		s.Cursor = cursor
	}
	changed := false
	for id, i := range s.activeMap() {
		old, exists := before[id]
		if !exists || Rank(i.Severity) > Rank(old.Severity) {
			s.Attention++
			changed = true
		}
	}
	s.trim(now)
	return changed
}
func (s *State) Reconcile(c Catalog, connected bool, downSince int64, detail string, now time.Time) bool {
	next := map[string]Issue{}
	ms := now.UnixMilli()
	if !connected && downSince > 0 && ms-downSince >= 5*time.Minute.Milliseconds() {
		next["connection"] = Issue{Key: "connection", Title: "Alerts are not arriving on this PC", Detail: Text(detail), Severity: "critical", Since: downSince}
	}
	if connected {
		for _, spec := range c.Sources {
			st := s.Sources[spec.ID]
			if st.ExpectBy > 0 && ms > st.ExpectBy {
				key := "source/" + spec.ID
				next[key] = Issue{Key: key, Title: spec.Name + " has not reported back", Detail: "It said it would report by then and has not. The last known issues are retained.", Severity: "warning", Since: st.ExpectBy}
				continue
			}
			if spec.MaxAge <= 0 {
				continue
			}
			at := st.Observed
			if at == 0 {
				at = s.Created
			}
			if ms-at > spec.MaxAge*1000 {
				key := "source/" + spec.ID
				next[key] = Issue{Key: key, Title: spec.Name + " has stopped reporting", Detail: "Current status cannot be confirmed. The last known issues are retained.", Severity: "warning", Since: at + spec.MaxAge*1000}
			}
		}
	} else {
		for key, i := range s.Local {
			if strings.HasPrefix(key, "source/") {
				next[key] = i
			}
		}
	}
	for key, problem := range s.Problems {
		id := "protocol/" + key
		i := Issue{Key: id, Title: "Alert data needs attention", Detail: problem, Severity: "critical", Since: ms}
		if old, ok := s.Local[id]; ok {
			i.Since = old.Since
		}
		next[id] = i
	}
	changed := false
	for key, old := range s.Local {
		if _, ok := next[key]; !ok {
			h := Incident{"monitoring", old, ms}
			s.History[h.ID()] = h
		}
	}
	for key, i := range next {
		if old, ok := s.Local[key]; !ok || Rank(i.Severity) > Rank(old.Severity) {
			s.Attention++
			changed = true
		}
	}
	s.Local = next
	s.trim(now)
	return changed
}
func (s *State) trim(now time.Time) {
	cutoff := now.Add(-KeepDays * 24 * time.Hour).UnixMilli()
	for id, h := range s.History {
		if h.Resolved < cutoff {
			delete(s.History, id)
		}
	}
	if len(s.History) <= MaxHistory {
		return
	}
	all := make([]Incident, 0, len(s.History))
	for _, h := range s.History {
		all = append(all, h)
	}
	slices.SortFunc(all, func(a, b Incident) int {
		if a.Resolved > b.Resolved {
			return -1
		}
		if a.Resolved < b.Resolved {
			return 1
		}
		return strings.Compare(a.ID(), b.ID())
	})
	s.History = map[string]Incident{}
	for _, h := range all[:MaxHistory] {
		s.History[h.ID()] = h
	}
}
