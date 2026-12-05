# alertstate

> A library of [ordos](https://forgejo.romaine.life/ordos/ordos): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ordos/alertstate`; what they need comes second.

Current alert conditions, kept apart from notification history, in the `at.alerts/v1` format: the
catalog of conditions, `Publish` (which persists current state before sending the latest complete
snapshot, then closed occurrences), and the state files the alerts listener keeps, read and replaced
through `os.Root` so a viewer holding `current.json` open never stops the listener
([AHT-219](https://openproject.home.romaine.life/wp/AHT-219)). It is public so a program outside the
alerts app publishes its own conditions: at-update reports a failed install here.

It was at-home-tools' `alertstate` package until shared packages got repositories of their own
([AGT-85](https://openproject.home.romaine.life/wp/AGT-85),
[AHT-258](https://openproject.home.romaine.life/wp/AHT-258)).

## Using it

```text
require forgejo.romaine.life/ordos/alertstate v0.1.0
```

```go
import "forgejo.romaine.life/ordos/alertstate"
```

### Rust

The crate in `rust/` (library name `alertstate`) is the whole Go package, each part compared
with the Go before it landed
([ATT-91](https://openproject.home.romaine.life/wp/ATT-91),
[ATT-52](https://openproject.home.romaine.life/wp/ATT-52)); the Go package stays until its last
Go user has converted.

- The model: `Issue`, `Incident`, `Message`, `SourceSpec`, `Catalog`, `Source`, `State` (read
  and written through [gojson](https://forgejo.romaine.life/ordos/gojson) as Go does),
  `decode`, `new_state`, `State::apply_batch`, `State::reconcile`, `text`, `rank`, `id`,
  `house_sources`, `house_catalog`, `parse_catalog`, `listener_lock`, `listener_stop`. Times
  are [gotime](https://forgejo.romaine.life/ordos/gotime)'s.
- The producer's side: `Publisher` and `Publisher::publish`, with `Published` the file it
  keeps. It sends with [netclient](https://forgejo.romaine.life/ordos/netclient)
  (`client: None` is netclient's shared client), and its `Cancel` (re-exported here) is the
  Go's context; `now: None` is the system's clock.
- The state files: `read`, `save`, `atomic`, `read_catalog`, through
  [goos](https://forgejo.romaine.life/ordos/goos)'s `Root`, so a viewer holding
  `current.json` open never stops its replacement, and every file error is worded as Go's.
- The listener's stop event: `stop_requested` (a `Cancel` that ends when the event is set) and
  `request_stop`, the same named event as the Go's, so either language stops the other's
  listener. Windows only, as the Go's.

The publisher takes goos's lock on `<file>.lock`, the one the Go takes, so a Go and a Rust
publisher of one source wait for each other.

```toml
alertstate = { git = "https://forgejo.romaine.life/ordos/alertstate", tag = "<the latest release tag>" }
```

## Testing

`go test ./...`; the storage tests are Windows-only. `cargo test` carries every Go test over,
and adds one for the stop event.

The comparison with Go runs only when `CMP_DIR` names a scratch folder: `go test -run
'^TestCompare' .` writes generated inputs and Go's answers there, and `cargo test compare --
--nocapture` checks the crate against them, printing the counts and every difference. On
2026-12-03 (Go 1.26.4, Windows):

- The model: 8,925 cases (601 sequences of 1,615 `ApplyBatch` and 781 `Reconcile` steps, each
  compared by its answer and the whole state after it, one of them past `MaxHistory`; 4,004
  messages through `Decode`, broken and oversized ones among them; 500 house catalogs; 13
  catalog files; 2,000 texts; the listener's names); every answer Go's.
- The publisher: 890 cases of 2,196 `Publish` calls, each against a raw server answering with
  the bytes the case scripts (21 kinds of answer: failures, redirects, cut-off bodies, a 1xx,
  garbage), each compared by its error, the file it left and every request it sent. Among them
  the Go test's outage and restart, 23 broken or odd files, six tokens, no folder, the lock or
  the file a folder, invalid conditions, a snapshot and a resolved one too large, pending
  past one run's 10 and past `MaxHistory`, a clock going back, a cancelled call. Every answer
  Go's but four kinds, all netclient's, not this crate's: a URL with no scheme is worded as
  the url crate words it (58 calls), a connection closed after a 1xx answer as `EOF` (68), a
  malformed status line as hyper words it (1), and a token byte that isn't UTF-8 is sent as
  U+FFFD (1), since netclient takes a header value as text.
- The state files: 1,518 `Read` cases (1,500 states the model made, half of them broken one
  way each; texts; a missing file, folder and parent; past `MaxHistory`) and 11
  `ReadCatalog` cases; every answer Go's. Where several saved sources (or incidents) are
  invalid, the Go names whichever its map gives first, which varies from run to run; the
  crate names the first by key, so the cases break at most one of each.
- The stop event: a Go listener (Go's `TestStopPeer`, run as a child) stopped by the crate's
  `request_stop`, the crate's listener stopped by Go's `RequestStop`, and each answering
  false with no listener.

Not compared: where the Go's `RequestStop` answers `true` together with the error of a failed
set, the crate answers the error alone. Nothing here was run against the real ntfy or the
real alerts listener; the scripted server and the stand-in files stand for them.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.
