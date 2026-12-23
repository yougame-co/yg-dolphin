# Peer-signed OMR archive v1

Staging and dev · Not tested yet

## Publish a match made on your own servers

Both peers use the normal [identity and result](IDENTITY.md) flow. A pool ticket
or YouGame account is unnecessary. Discover the absolute `results` and `replays`
bases from `GET https://staging.yougame.co/.well-known/omc/issuer.json`. Document
1.0 lists pools by agreement major. Select the highest common minor in the same
major. This slice handles OMC0 with identities (0.1–0.4). Ignore optional fields.

1. At admission verify both participating mode declarations and freeze their SHA-256
   digests in host, guest order. Resolve each omitted `shareReplay` as true. Set
   the actual audience. For a private, friends, code or invite match, or either
   opt-out, send the result alone. Never infer permission from the uploader.
2. POST the [receipt](IDENTITY.md#receipt) bytes to `<results>/receipts` as usual.
   Only a complete result is eligible. Each peer uses its own session key and
   its own confirmed recording. Supply a profile validator which positively
   recognizes the entire setup as safe game data. If it can contain a name, chat,
   local path, network address or other private data, do not attest it. Redacting
   bytes after play would break the signed setup hash.
3. Use [omc_archive](../include/omc/archive.h). The driver calls
   `omc_archive_publish` on the evidence worker with a snapshot of the policy
   and recording. Independent servers can relay an envelope already signed by
   both peers. No relay ever needs either private key. Personal exports and
   their quota, names and Watch paths stay separate.

For a Dolphin fork that already links libcurl, include `OmcKitArchive.h`. Use
the profile's existing setup validator and verified mode policy. Keep the
configuration and callback context alive until Detach. Replace the transport
with your own POST callback for another discovered base.

```cpp
omc_archive archive = VerifiedReplayPolicyForThisMatch(); // size, profile, mode, minor, audience, both policies and hashes
archive.safe_setup = ProfileAllowsPublicSetup;
archive.post = OmcKit::PostStagingReplay;
options.archive = &archive;  // keep options.receipt, then Attach(options)
```

A host whose own uploader trades the votes sets `archive.handoff` instead of
`post`. Publish then hands over this peer's single-signature vote and the
public file together, once, and reports pending. The Dolphin kit does this for
YouGame queue matches through `yg_online_archive_vote`, with no fork lines
(kits/dolphin/README.md, "Shared replays").

The built-in transport uses only the staging collection and retries transient
errors and receipt races twice. An unmatched vote stays pending. The second
peer can publish, and both peers can retry. For a custom host drain the
worker before replacing its context. For a session you drive directly, call
`omc_archive_publish` before disposing of the session and recording.

## Queue seat declarations

For Find's built-in public OMC0 archive, each signing seat sends its own
declaration in HELLO field 6 before play. Version 1 is exactly 34 bytes, in order.

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | 1 | Version 1 |
| 1 | 32 | SHA-256 digest of this seat's declaration |
| 33 | 1 | 1 permits sharing, 0 vetoes it |

A kit seat uses its [queue admission](../kits/dolphin/README.md#shared-replays-auto-publish-no-fork-lines).
Other clients can use a different declaration. Both peers sign the same ordered
pair of digests, host first. An absent or empty field retains the legacy kit
pair of identical digests. A nonempty unrecognized value, duplicate, zero digest
or veto suppresses the kit's vote. Play and receipts are unaffected. Field 11
is for picks. The signed placement ticket travels separately in identity field 7.

For an offline mixed test, configure `tests/dolphin_find` with
`-DOMC_TEST_ORCA=/path/to/orca` at revision `80babc8485`, build
`test_orca_archive`, then run `ctest -R mixed_queue_archive` in that build
directory. Both host orders use the external session and archive sources with
an in-memory issuer and replay service.

## Wire and verification

Use `application/octet-stream`, a BE u32 JSON byte count, UTF-8
`{manifest,signatures}` (at most 4096 bytes), then the file (at most 8 MiB).
The signed projection is compact JCS in this exact order, with lowercase hex.

```json
{"agreement":0,"audience":"public","bytes":432,"declarations":["<host hash>","<guest hash>"],"engineRelease":"","match":"<32 hex>","minor":4,"receipt":"<64 hex>","setupSafe":true,"sha256":"<file hash>","shareReplay":[true,true],"v":1}
```

Each session key signs ASCII `omc replay1` followed by the raw SHA-256 of
that projection. The receipt ID binds the ordered keys, roster, game, mode,
fingerprint, setup and final result. The policy fields are attested by both
peers. OMC0 does not carry independently verifiable developer declarations.
The member verifies them at admission. OMC1 ticket policy is separate future work.

POST to `<replays>/votes` with no file and your 128-hex signature in the
two-element host/guest array, null for the other. 404 means the receipt is
missing, 202 pending, 200 the other signature in plain hex. Verify it before
sending any file. POST to `<replays>` with both signatures and the file.
201 added, 200 duplicate, 409 conflict. Retry the same bytes after a lost reply.

[OMR0](OMR.md) is rebuilt in chunk order. HEAD is exactly contract=omc-0,
profile, mode, fingerprint, build=shared, then engine_release only when known.
Use public identifiers only. SETP (1–524288 bytes) matches the receipt digest.
STRT precedes INPT (at most 16 MiB unpacked, 1024 bytes per port per frame).
Use canonical packing, the signed ports, all confirmed frames and no predictions.
Check unpacked SHA-256, strictly increasing in-range HASH checkpoints if present,
RSLT including XXH3, L1 and all result rows, and ENDS. Omit PROF and all extras.

GET `<replays>?game=&mode=&match=&player=&since=` with any subset of the
filters (player key, inclusive Unix seconds). Follow `next` as `after`.
GET `<replays>/<match>` for signed metadata, append `/body` for raw OMR.
Fetch the receipt by ID, verify its bytes and the expected match, compare policy
and call `omc_archive_verify` with the two decoded signatures before handing the
file to [Watch](../kits/dolphin/README.md#watch-a-saved-match). Watch checks
the start, intermediate and final states by running the simulation. A missing
or withdrawn entry is 404. Never fall back to a player's personal recording.

Generate an interoperability fixture with
`test_identity --archive packet.bin vectors/receipts.txt` in the repository root.
It uses the same synthetic two-peer match as the complete receipt vector.
