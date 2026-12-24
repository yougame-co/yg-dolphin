# One contested seat, one commit

This experiment builds only under `go test`. It uses an in-process HTTP handler,
synthetic owners and a temporary snapshot. It changes no matchmaker endpoint,
ticket, game or public format.

From `matchmaker/`, run the proof or replay a schedule with

```sh
go test -count=1 -timeout=20m -parallel=12 -v ./poolhost
go test -count=1 -v ./poolhost -run '^TestPoolRace$/^N4$/^seed37$'
```

## Who decides

The Go client calls `mm.Form` with rating first. The independent Rooms stand-in
prefers A's region. They read the same free listing and propose A–B and A–C.
In fours, both also want D and E. A sees both offers directly and prefers C.
If Go gets the hold first, A declines and Go backs off. A lost vote lets the
whole hold expire. When C is absent, A accepts B immediately.

The host knows one pool and one authorized search ID per seat. It verifies
Ed25519 signatures on writes, rejects stale versions and checks that a proposer
has a listed seat in the roster. A member gets up to four outstanding seats
and twelve new claim attempts per second. The rate window is process-local.
The host never picks opponents or changes a submitted lineup.

One writer serializes each request. A claim holds all its seats for at most
five seconds within the signed 30-second listings. The last yes records the
commit in the same snapshot as the votes. Each signature covers the claim ID,
proposer, deadline and every ordered entry including its version and declaration
hash. The committed claim is the single decision the clients use to start.
Owners recover by ID before reusing a seat, even after a local timeout.

## What the proof covers

- Seeds 1–1000 per size vary virtual delivery times, retries, omissions and
  duplicates. An entire vote can disappear in the first two rounds. The test
  reopens the host from disk after a hold and after voting, discards the client
  replies and retries past expiry. It checks every committed signature, every
  seat, one start per winner and the losing player's original listing.
- Liveness counts runs where the contested player A gets a match. The harness
  assumes eventual delivery, both offers visible to A and a proposer that
  respects a decline. This is a bounded experiment, not a general fairness
  guarantee.
- Separate cases send concurrent requests and kill a child host immediately
  before and after replacing the snapshot, on both reservation and final vote.
  Each restart reads the same file. These are process crashes on a local
  filesystem with atomic rename. Power loss and multiple writers are outside
  this test.
