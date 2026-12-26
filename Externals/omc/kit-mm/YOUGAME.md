# Running kit-mm against YouGame's queue

```sh
node kit-mm/bin/kit-mm.mjs --target yougame --matchmaker https://staging.yougame.co \
  --game project-rollback --mode unranked [--pool-name <name>] [--channel <prefix>]
```

**Staging only, never production, never a real account.** The CLI refuses `yougame.co` and its workers.dev fallback.
Every simulated computer is a throwaway guest (fresh session and player keys), and every check queues in its own kit
channel (`test-kitmm-<random>-<n>`), so kit guests never meet staging testers or each other's checks.

## The queue request

The kit reads `matchmaker` from `<site>/.well-known/omc/issuer.json` (`https://staging.yougame.co/api/omc`) and posts
to `<matchmaker>/queue` (web/src/app/api/omc/queue/route.ts):

- headers `omc-time` (decimal seconds), `omc-nonce` (random, base64url), `omc-session` (the session key, base64) and
  `omc-sig`, the session key's Ed25519 signature over
  `"omc queue1" ‖ url ‖ 0x00 ‖ omc-time ‖ 0x00 ‖ omc-nonce ‖ 0x00 ‖ SHA-256(body)`;
- body `{game, pool: {profile, fingerprint, mode, channel, name?}, identities: [{session, seats: [{player, notAfter,
delegation}]}]}`, one identity with one seat, the delegation over `"omc deleg1" ‖ profile ‖ session ‖ 0 ‖ notAfter`.

YouGame takes the declaration from the listing (`--game`, `--mode`; `--pool-name` when the mode has more than one
pool), so the kit registers none. A 429 (30 queue requests a minute per address) or a 503 is waited out and signed
again, so a full run takes several minutes.

The answer's `socket` (`wss://<rooms>/match?ticket=…&accept=1`) is opened with the same four `omc-*` headers on the
upgrade request (<example code>), signed the same way over the socket URL exactly as returned and an empty body:
`"omc queue1" ‖ socket url ‖ 0x00 ‖ time ‖ 0x00 ‖ nonce ‖ 0x00 ‖ SHA-256("")`. A refusal is HTTP 401 before the upgrade
(`socket_unsigned`, `socket_signature`, or `clock` with the server's time, which the kit retries with once). The URL
holds a ticket, so the kit never logs, prints or reports it. `lib/wsclient.mjs` opens it, because the global WebSocket
can neither send headers nor show a refused upgrade's answer. Until <example code> is deployed, YouGame ignores the headers and
`auth.socket-other` FAILs (anyone holding the URL opens it).

## What changes on YouGame

All of it is in `lib/yougame.mjs`, which reads YouGame's old frame names (`t`, `until`) as well as the current ones
(`type`, `expires`).

- `accept` carries the computer's player keys (`identity`, rooms/src/queue-ticket.ts); go then carries `signedTicket`
  beside the room's own `ticket`. The kit checks the signed one.
- Decline closes the decliner's socket with 4001, silence with 4002; the kit records these as `closed` messages.
- `didnt-start {proposal}`; the others get `{cancelled, reason: "didnt-start"}`. The socket stays open 90 s after go.
- issuer.json's `honours` is `{prefer: [], attributes: false, rating_hint: false}`. The kit reads it on any target:
  checks that need what a matchmaker says it does not honour SKIP with that reason.

| Check                                                    | On YouGame                                                                                                  |
| -------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| `rule2.require-both-sides`, `rule3.*`, `rule5.wait-kept` | SKIP: issuer.json says `honours.attributes: false` (and `prefer: []` for rule3)                             |
| `rule2.maxgap-stricter`                                  | SKIP: issuer.json says `honours.rating_hint: false`                                                         |
| `rule4.pool-first`                                       | channel only: profile and fingerprint are not in YouGame's pool, the mode is the listing's                  |
| `auth.socket-other`                                      | expects HTTP 401 before the upgrade for another computer's key                                              |
| `go.secret`                                              | WARN: YouGame's go names a room (with a room ticket) instead of a shared secret                             |
| `reconnect.keeps-place`                                  | runs after accept (<example code>); a dropped search keeps its place 60 s                                     |
| `reconnect.replays-proposal`, `reconnect.replays-go`     | run: a proposal (same id) or go missed while the socket was down arrives on reconnect (<example code>, <example code>) |
| everything else, all other `auth.*` included             | runs as on an OMC matchmaker                                                                                |

The self-test runs the adapter against the fake's YouGame flavor, which copies all of the above
(`node kit-mm/test/selftest.mjs`).
