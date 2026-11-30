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

## Testing

`go test ./...`; the storage tests are Windows-only.

## Shipping

A library: the `release-module` topic in
[pipeline-templates](https://forgejo.romaine.life/romaine-life/pipeline-templates)' `fleet.json`
tags each merge that changes the code, and every fleet repository whose `go.mod` requires it
gets a take-up. Forgejo pushes it to its public GitHub copy, which `proxy.golang.org` serves to
builds outside CI.
