# The conformance kit

```
omc kit <your adapter> <match.omr>... [--frames n] [--no-net] [--out folder]
```

It never links your build. It runs an **adapter**: any executable or script you write that drives
your build without a window or sound. `examples/toy.c` is a complete one.

| Test | Checks | Adapter command |
| ---- | ------ | --------------- |
| C2   | the start of a recorded match is the same | `replay` |
| C3   | every checkpoint of it is the same | `replay` |
| C4   | a live match at 0, 40, 100 and 200 ms, with up to 5% of packets lost | `join` |
| C4   | it refuses an unfair or broken match, and leaves one that has stalled | `join` |
| C8   | the gameplay fingerprint of a game folder | `fp` |

Exit 0 when the command ran. Exit 77 means "my build can't do this yet" and counts as skipped.
Anything else fails, even when the records came out right: a build that crashes on exit isn't done. A
replay may take three times as long as the match did, plus ten minutes. Output goes to `adapter.log` in the kit's folder. (C1, the exact packets, is this
library's own test: `vectors/toy.txt`, [WIRE.md](WIRE.md).)

Real matches to start with, recorded by Brawl Online: `vectors/brawl-pplus@0/`. In `zelda-sheik-fox.omr`
Zelda transforms, so the game loads a file mid-match: it splits there when that load doesn't finish
before the next frame.

## `replay <in.omr> <out.omr> [<in.omr> <out.omr> ...]`

For each pair, so one start of the game can serve them all:

1. Read the setup record (`SETP`), apply it, run the start normalizer.
2. Write the L1 of the state before the first frame: `omc_record_set_start_l1`.
3. Feed the recorded inputs (`INPT`), frame by frame, with no network and no rollback.
4. Write the L1 at every checkpoint: `omc_record_add_hash`.
5. When the environment variable `OMC_PROOF=1` is set, also write every frame's fields with
   `omc_record_add_proof`, as many as you can read. The kit and `omc diff in.omr out.omr` then name the
   first frame and field that differ, not just the first bad checkpoint.

For `brawl-pplus@0`, also store your own setup record, read **before** you apply the recorded start
values (`omc_bpp0_start_from_ram` and your own extras, then `omc_record_set_setup`). Applying them makes
the start equal by force; the kit lists the values that weren't, which is where two builds load a stage
differently.

Every checkpoint in the record must come back, so run to the end of its inputs.

A build on the match driver (`omc/driver.h`, every kit) gets all of this from the driver: start it with
`OMC_REPLAY=<in.omr>` and `OMC_OUT=<out.omr>` (plus `OMC_PROOF=1`), or call `omc_drv_replay`. The driver
loads the setup through `load`, waits for `barrier` and keeps the build's own setup from it, applies the
recorded start through `start`, hands out the recorded frames with no waiting, takes the record's
checkpoints, asks `host.proof` for proof rows, and writes `out.omr` with the build's own fingerprint once
the record's last frame has run. The adapter's script starts the game once per pair.

Optional, for the playback check ([PLAYBACK.md](PLAYBACK.md)): beside each `out.omr`, write `out.omr.files`
listing the files the game opened during that replay, one path per line, relative to the game folder.

When your build refuses a recording (another netcode version, a setup it can't load), write
`out.omr.skip` beside it: one line saying why. The check lists that recording as skipped with your reason,
never as a pass, even if an `out.omr` also came back from playing it anyway.

## `join <code> <in.omr> <port> <out.omr>`

For the two-machine OMC0 adapter, the kit reads the occupied ports from the record. The host plays
all but the last occupied port in ascending order. Your build joins with `omc_udp_join(code)` and
plays that last `<port>` with its inputs from `in.omr`, frame for frame at input delay 0.

For the OMC1 mesh, run `ctest -R omc1_vectors --output-on-failure` in the C build directory.
It exercises the frozen 1+1, 2+1, 2+2, 2+1+1 and 4×1 traces plus the private-room receipt cases.
The independent checks use `ctest -R ctypes_omc1` in the toy2 build, `go test -run TestOMC1
./omcfmt ./mm` in `matchmaker`, and `node kit-mm/test/vectors.test.mjs` at the repository root.

1. Offer the record's mode and fingerprint. Load at `OMC_SETUP`, `omc_ready` after `OMC_BARRIER`.
2. The match ends at the record's last checkpoint, not when the game says so. Call `omc_finish` after
   that frame, with its L1 and no ports.
3. Keep calling `omc_update` for a second, save `omc_session_record` to `out.omr`, exit 0. Every
   checkpoint must be in it.

If your build signs results ([IDENTITY.md](IDENTITY.md)), the kit signs too and checks yours. It is optional.

Then come hosts that break the contract: a nonsense setup, ports that don't match it, 99 stocks, a start
frame that never comes, a setup changed at the barrier, a second setup mid-match, and inputs that stop
while packets keep coming. Your build passes by leaving within 30 seconds, which the library does for you
with `check` set. Nothing to add to the adapter: stop at `OMC_LEFT` with any exit code.

The last one (`brawl-pplus@0`) sends pads with values no controller gives. Your build passes when its game
never gets them: `clean` set. The match then ends in `OMC_DESYNC` on its last frame.

You have five minutes to connect, so a slow boot is fine. `--frames` sets the length (1800).

## Two-seat netsim

C4 names cases by nominal round trip. In [tools/kit.c](../tools/kit.c), each packet
gets `one_way_us` plus a non-negative random delay from 0 through `jitter_us - 1`
microseconds (zero when disabled). The stock 40, 100 and 200 ms cases add up to
9,999 µs **each way**. Change the `nets[]` entries and rebuild to tune C4.

Run the standalone proxy with Python 3.7+ for two local UDP seats.

```sh
python tools/two_seats.py --ports 7000 7001 7002 --rtt 60 --jitter 8
```

Set `OMC_MACHINE` to 0 and 1 and `OMC_UDP_PORT` to 7001 and 7002 respectively.
Give both drivers the same fresh `OMC_SECRET` (16 random bytes in hex) and
`OMC_PEERS=127.0.0.1:7000`. Stop the proxy with Ctrl+C. The
[two-NoGUI command](../kits/dolphin/README.md#two-seats-on-one-machine) starts
this proxy and sets those values for you.

`60 ms ±8` means 52–68 ms round trip before scheduling overhead. Each direction
independently adds a uniform 0–8,000 µs to 26,000 µs (C4 values `26000, 8001`),
giving 26–34 ms one way. `--rtt 120 --jitter 8` gives 56–64 ms (`56000, 8001`).
The proxy injects no loss.

With `--run`, [the Project+ input script](../tools/two_seats.h) picks characters and
a stage, then walks, attacks and jumps until the frame 3720 checkpoint. The driver
normally chooses input delay automatically. This test calls `omc_drv_set_delay(drv, 0)`
to exercise rollback. The replay budget can still raise effective delay. The runner
stops its two processes once both journals are saved or after five minutes.

## `fp <folder> <out.txt>`

Write the folder's fingerprint to `out.txt` as 64 hex digits. The kit gives you four tiny folders.
