package alertstate

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"slices"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
)

type Doer interface {
	Do(*http.Request) (*http.Response, error)
}
type Publisher struct {
	File, Source, URL, TokenFile string
	Client                       Doer
	Now                          func() time.Time
	ExpectBy                     int64 // See Message.
}
type Published struct {
	Revision int64      `json:"revision"`
	Current  []Issue    `json:"current"`
	Pending  []Incident `json:"pending"`
}

// Publish persists current state before transport, sends the latest complete
// snapshot first, then closed occurrences. A recovered condition that could not
// be sent while active goes only into history; it is never replayed as current.
func (p Publisher) Publish(ctx context.Context, issues []Issue) error {
	if p.Now == nil {
		p.Now = time.Now
	}
	if p.Client == nil {
		p.Client = netclient.Client()
	}
	unlock, err := lock(p.File + ".lock")
	if err != nil {
		return err
	}
	defer unlock()
	var old Published
	b, err := os.ReadFile(p.File)
	if err == nil {
		if err = json.Unmarshal(b, &old); err != nil {
			return err
		}
		if old.Revision < 1 || old.Current == nil {
			return fmt.Errorf("invalid persisted producer state")
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	now := p.Now()
	ms := now.UnixMilli()
	current := append([]Issue{}, issues...)
	for n, i := range current {
		i = i.clean()
		if i.Since == 0 {
			for _, before := range old.Current {
				if before.Key == i.Key {
					i.Since = before.Since
					break
				}
			}
		}
		if i.Since == 0 {
			i.Since = ms
		}
		current[n] = i
	}
	state := Published{Revision: max(ms, old.Revision+1), Current: current, Pending: old.Pending}
	for _, before := range old.Current {
		exists := slices.ContainsFunc(current, func(i Issue) bool { return i.Key == before.Key && i.Since == before.Since })
		if !exists {
			state.Pending = append(state.Pending, Incident{p.Source, before, ms})
		}
	}
	cutoff := now.Add(-KeepDays * 24 * time.Hour).UnixMilli()
	state.Pending = slices.DeleteFunc(state.Pending, func(h Incident) bool { return h.Resolved < cutoff })
	if len(state.Pending) > MaxHistory {
		state.Pending = state.Pending[len(state.Pending)-MaxHistory:]
	}
	m := Message{Schema: Schema, Kind: "snapshot", Source: p.Source, Revision: state.Revision, Observed: ms, ExpectBy: p.ExpectBy, Issues: current}
	wire, err := json.Marshal(m)
	if err != nil {
		return err
	}
	if _, err = Decode(wire); err != nil {
		return err
	}
	if err = Save(p.File, state); err != nil {
		return err
	}
	token, err := os.ReadFile(p.TokenFile)
	if err != nil {
		return err
	}
	if strings.TrimSpace(string(token)) == "" {
		return fmt.Errorf("alert-state credential is missing")
	}
	post := func(m Message) error {
		message, err := json.Marshal(m)
		if err != nil {
			return err
		}
		if len(message) > MaxMessage {
			return fmt.Errorf("current alert snapshot is too large")
		}
		body, _ := json.Marshal(map[string]any{"topic": "alert-state", "title": "Current alert state", "message": string(message), "priority": 1})
		req, err := http.NewRequestWithContext(ctx, "POST", strings.TrimRight(p.URL, "/")+"/", bytes.NewReader(body))
		if err != nil {
			return err
		}
		req.Header.Set("Authorization", "Bearer "+strings.TrimSpace(string(token)))
		req.Header.Set("Content-Type", "application/json")
		// A repeat after a lost answer is dropped by its revision (a snapshot) or its
		// incident ID (a resolved one), so it is safe to resend.
		response, err := p.Client.Do(netclient.Idempotent(req))
		if err != nil {
			return err
		}
		_, readErr := io.Copy(io.Discard, io.LimitReader(response.Body, 1<<20))
		response.Body.Close()
		if response.StatusCode/100 != 2 {
			return fmt.Errorf("alert-state delivery answered %s", response.Status)
		}
		return readErr
	}
	if err = post(m); err != nil {
		return err
	}
	for n := 0; n < 10 && len(state.Pending) > 0; n++ {
		incident := state.Pending[0]
		h := Message{Schema: Schema, Kind: "resolved", Source: p.Source, Revision: state.Revision, Observed: ms, Incident: &incident}
		if err = post(h); err != nil {
			return err
		}
		state.Pending = state.Pending[1:]
		if err = Save(p.File, state); err != nil {
			return err
		}
	}
	return nil
}
