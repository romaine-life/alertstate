# alertstate

> A library of [ordos](https://forgejo.romaine.life/ix/ix): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ix/alertstate`; what they need comes second.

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

**Go** (the package `alertstate`, for its Go users until they convert):

```text
require forgejo.romaine.life/ix/alertstate v0.1.0
```

```go
import "forgejo.romaine.life/ix/alertstate"
```

**C** (`include/alertstate.h`, a component of the ix world, [ORD-167](https://openproject.home.romaine.life/wp/ORD-167),
[ORD-229](https://openproject.home.romaine.life/wp/ORD-229)). It replaced the Rust crate, which is in
this repository's history up to the port; the Go package stays beside it until its last Go user
has converted ([ORD-122](https://openproject.home.romaine.life/wp/ORD-122)). A world component builds it in
through Ammon, beside ix/base, ix/decl, ix/netclient and ix/platform:

```c
#include "alertstate.h"

struct alertstate_publisher p = {
    .file = state_file,
    .source = STR("at-update"),
    .url = STR("https://ntfy.home.romaine.life"),
    .token_file = token_file,
};
struct alertstate_issue issues[1] = {0}; // its strings are struct bufs, filled with buf_put
// ...
struct error err;
if (alertstate_publish(&p, nullptr, issues, 1, &err) != status_ok) {
    // err.text: the Go's words
}
```

| Rust | C |
| --- | --- |
| `Issue`, `Incident`, `Message`, `SourceSpec`, `Catalog`, `Source`, `State`, `Published` | `struct alertstate_issue` and the rest (decl records, `alertstate_issue_decl` and the rest, read as Go reads them and given back with `decl_drop`); the state's maps are decl maps, lists in key order |
| `decode`, `new_state`, `text`, `rank`, `id` | `alertstate_decode`, `alertstate_new_state`, `alertstate_text`, `alertstate_rank`, `alertstate_id` (and `alertstate_incident_id`) |
| `State::apply_batch`, `State::reconcile` | `alertstate_apply_batch`, `alertstate_reconcile` (and `alertstate_trim`) |
| `house_sources`, `house_catalog()`, `parse_catalog` | `alertstate_house_sources[]`, `alertstate_house_catalog(&seen, &c)`, `alertstate_parse_catalog` |
| `listener_lock`, `listener_stop` | `alertstate_listener_lock`, `alertstate_listener_stop` |
| `read`, `save`, `atomic`, `read_catalog` | `alertstate_read`, `alertstate_save` (given the record's `decl_type`), `alertstate_atomic`, `alertstate_read_catalog` |
| `Publisher { client: None, now: None, .. }.publish(&cancel, &issues)` | `struct alertstate_publisher` (`client` nullptr is netclient's shared client; `now` nullptr the system clock, else called with `now_ctx`), `alertstate_publish(&p, cancel, issues, count, &err)` |
| `stop_requested`, `request_stop` | `alertstate_stop_requested` (a netclient cancel that ends when the event is set), `alertstate_request_stop`; Windows only, as the Go's |
| gotime's times | `int64_t` Unix milliseconds |
| a `Cancel` | netclient's `struct netclient_cancel *`; nullptr where a call never needs to end early |

Messages and state are written as Go's `json.Marshal` writes them: fields in order, the empty
optional ones left out, `nil` lists and maps as `null`, and `<`, `>`, `&`, U+2028 and U+2029
escaped. An occurrence's ID is half the SHA-256 of its source, key and start, through mbedTLS's PSA
(which `netclient_crypto_start` readies), so it is the Go's. The publisher takes the lock on
`<file>.lock` the Go takes, so a Go and a C publisher of one source wait for each other, and the
stop event is the Go's named event, so either language stops the other's listener.

## Testing

`go test ./...` for the Go package (the storage tests are Windows-only), and for the C:

```sh
ammon . --name ix/alertstate --with ix/base=<checkout> --with ix/decl=<checkout>     --with ix/netclient=<checkout> --with ix/platform=<checkout> --with ix/logline=<checkout>     --with ix/pcre2-world=<checkout> --outside <ix/ix checkout>/release/outside.pin
```

`test/alertstate_test.c` carries the Rust's tests, and adds the checks the Rust left to its
comparisons with the Go (decoding's refusals, IDs, text, the catalog, history's trimming, the
listener's names), against a stand-in ntfy on a local port (`test/server.h`, feed-client's) and
temporary folders.

Where the C differs from the Go:

- Where the Go's `RequestStop` answers `true` together with the error of a failed set, the C
  answers the error alone.
- Where several saved sources (or incidents) are invalid, the Go names whichever its map gives
  first, which varies from run to run; the C names the first by key.
- A file's failure is worded as ix/platform words it (`can't open <path>: ...`), not as Go's `os`
  package. platform opens files shared for deleting and renames with POSIX semantics
  ([ORD-230](https://openproject.home.romaine.life/wp/ORD-230)), which is what keeps a viewer
  holding `current.json` open from stopping the listener.
- JSON is read with [decl](https://forgejo.romaine.life/ix/decl): its words for JSON that won't
  read, keys matched exactly where Go's match in any case, and a wrongly typed value failing the
  read.
- `problems` is a plain map: none and empty are the same, and both are left out.
- `HouseCatalog` takes the state whose sources it adds; the publisher's clock is a function pointer.
- Text turns a byte that isn't UTF-8 into U+FFFD; quoting in decode's errors takes a code point
  Unicode hasn't assigned as printable.
- A token byte that isn't UTF-8 is sent as it is (the Rust sent U+FFFD).
- netclient's wording carries over, as in the Rust: a connection closed after a 1xx answer is
  `EOF`, and a malformed status line or URL is worded as curl's.

## Shipping

The C is built into ix.exe by the world (kb c-world-birth-playbook), not taken by tag. The Go
package's Go users take its existing tags until they convert.
