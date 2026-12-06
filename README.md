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

Where the crate differs from the Go:

- Where the Go's `RequestStop` answers `true` together with the error of a failed set, the
  crate answers the error alone.
- Where several saved sources (or incidents) are invalid, the Go names whichever its map gives
  first, which varies from run to run; the crate names the first by key.
- netclient's wording, not this crate's: a URL with no scheme is worded as the url crate words
  it, a connection closed after a 1xx answer as `EOF`, a malformed status line as hyper words
  it, and a token byte that isn't UTF-8 is sent as U+FFFD, since netclient takes a header
  value as text.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.
