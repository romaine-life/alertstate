# alertstate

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
require forgejo.romaine.life/romaine-life/alertstate v0.1.0
```

```go
import "forgejo.romaine.life/romaine-life/alertstate"
```

### Rust

The crate in `rust/` (library name `alertstate`) takes the Go package over a part at a time,
each part compared with the Go before it lands
([ATT-91](https://openproject.home.romaine.life/wp/ATT-91),
[ATT-52](https://openproject.home.romaine.life/wp/ATT-52)); the Go package stays until its last
Go user has converted. Its first part is the model: `Issue`, `Incident`, `Message`,
`SourceSpec`, `Catalog`, `Source`, `State` (read and written through
[gojson](https://forgejo.romaine.life/romaine-life/gojson) as Go does), `decode`,
`new_state`, `State::apply_batch`, `State::reconcile`, `text`, `rank`, `id`,
`house_sources`, `house_catalog`, `parse_catalog`, `listener_lock`, `listener_stop`. Times
are [gotime](https://forgejo.romaine.life/romaine-life/gotime)'s. The publisher, the state
files and the listener's stop event come next.

```toml
alertstate = { git = "https://forgejo.romaine.life/romaine-life/alertstate", tag = "<the latest release tag>" }
```

## Testing

`go test ./...`; the storage tests are Windows-only. `cargo test` carries the Go tests of each
part over.

The comparison with Go runs only when `CMP_DIR` names a scratch folder: `go test -run
TestCompare .` writes generated inputs and Go's answers there, and `cargo test compare --
--nocapture` checks the crate against them, printing the counts and every difference. On
2026-12-03 (Go 1.26.4): 8,925 cases (601 sequences of 1,615 `ApplyBatch` and 781 `Reconcile`
steps, each compared by its answer and the whole state after it, one of them past
`MaxHistory`; 4,004 messages through `Decode`, broken and oversized ones among them; 500
house catalogs; 13 catalog files; 2,000 texts; the listener's names); every answer Go's.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.
