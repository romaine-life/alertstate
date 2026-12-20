# alertstate

> A library of [ordos](https://forgejo.romaine.life/ix/ix): ordos is its first consumer,
> and what ordos needs decides a change here. Repositories outside ordos use it too, from
> `forgejo.romaine.life/ix/alertstate`; what they need comes second.

Current alert conditions, kept apart from notification history, in the `at.alerts/v1` format. In
ix (the C) it is how a part keeps its own conditions: `alertstate_publish` keeps a source's current
state in its file before anything is put, then hands the latest complete state, with the occurrences
that closed, to the put its caller gives (ix's feed puts them on the house's records,
`feeds_conditions_put`), and every PC's Active alerts shows them. A publisher given a `get` keeps no
file: its state before is taken back from where it puts (`feeds_conditions_get`, the house's
records), so a source that moves between PCs, as ix/automations does with its lease, keeps each
condition's start; one whose closing put was refused is closed by the next publish. Nothing in the C reaches ntfy
(SES-1020): the listener, the catalog of other systems' monitors and the ntfy publish are gone from
it. The state files are read and replaced so a viewer holding one open never stops a writer
([AHT-219](https://openproject.home.romaine.life/wp/AHT-219)).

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
this repository's history up to the port. A world component builds it in through ix/builder,
beside ix/base, ix/decl, ix/gotext, ix/logline and ix/platform:

```c
#include "alertstate.h"
#include "feeds.h"

struct alertstate_publisher p = {
    .file = state_file,
    .source = STR("house-program/nelsonpc"),
    .put = feeds_conditions_put, // put_ctx nullptr: this PC's house member
};
struct alertstate_issue issues[1] = {0}; // its strings are struct bufs, filled with buf_put
// ...
struct error err;
if (alertstate_publish(&p, issues, 1, &err) != status_ok) {
    // err.text; the state stays in its file, and the next publish puts it
}
```

| Rust | C |
| --- | --- |
| `Issue`, `Incident`, `Message`, `Source`, `State`, `Published` | `struct alertstate_issue` and the rest (decl records, `alertstate_issue_decl` and the rest, read as Go reads them and given back with `decl_drop`); the state's maps are decl maps, lists in key order |
| `decode`, `new_state`, `text`, `rank`, `id` | `alertstate_decode`, `alertstate_new_state`, `alertstate_text`, `alertstate_rank`, `alertstate_id` (and `alertstate_incident_id`) |
| `trim` | `alertstate_trim` |
| `read`, `save`, `atomic` | `alertstate_read`, `alertstate_save` (given the record's `decl_type`), `alertstate_atomic` |
| `Publisher { now: None, .. }.publish(&cancel, &issues)` | `struct alertstate_publisher` (`put` and `put_ctx` where the state goes; `now` nullptr the system clock, else called with `now_ctx`; `get` and `get_ctx` where the state is taken back from, in place of `file`), `alertstate_publish(&p, issues, count, &err)` |
| gotime's times | `int64_t` Unix milliseconds |

Messages and state are written as Go's `json.Marshal` writes them: fields in order, the empty
optional ones left out, `nil` lists and maps as `null`, and `<`, `>`, `&`, U+2028 and U+2029
escaped. An occurrence's ID is half the SHA-256 of its source, key and start (ix/base's), so it is
the Go's. The publisher takes the lock on `<file>.lock` the Go takes, so two publishers of one
source wait for each other.

## Testing

`go test ./...` for the Go package (the storage tests are Windows-only), and for the C,
`genesis part <ix/ix commit> ix/alertstate=<this checkout>`.

`test/alertstate_test.c` carries the Rust's tests, and adds the checks the Rust left to its
comparisons with the Go (decoding's refusals, IDs, text, history's trimming), with a made-up put and
temporary folders.

Where the C differs from the Go:

- Where several saved sources (or incidents) are invalid, the Go names whichever its map gives
  first, which varies from run to run; the C names the first by key.
- A file's failure is worded as ix/platform words it (`can't open <path>: ...`), not as Go's `os`
  package. platform opens files shared for deleting and renames with POSIX semantics
  ([ORD-230](https://openproject.home.romaine.life/wp/ORD-230)), which is what keeps a viewer
  holding a state file open from stopping its writer.
- JSON is read with [decl](https://forgejo.romaine.life/ix/decl): its words for JSON that won't
  read, keys matched exactly where Go's match in any case, and a wrongly typed value failing the
  read.
- `problems` is a plain map: none and empty are the same, and both are left out.
- The publisher's clock is a function pointer, and where its state goes is the caller's put, not
  ntfy.
- Text turns a byte that isn't UTF-8 into U+FFFD; quoting in decode's errors takes a code point
  Unicode hasn't assigned as printable.

## Shipping

The C is built into ix.exe by the world (kb c-world-birth-playbook), not taken by tag. The Go
package's Go users take its existing tags until they convert.
