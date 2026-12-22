# toy2: the toy game, written a second time

A second build of `toy@0`, made from [RULES.md](RULES.md) in Python, sharing no code with the C toy
(`examples/toy.h`). It has its own game, its own L1 hash (XXH3-64, checked against libomc's on every length
up to 2 kB and some long ones) and its own match-record reader and writer. Only the network goes through
libomc's public C API, by ctypes, the way any build would use the library.

The separate [OMC1 bindings](omc1.py) expose ABI v4 alongside the existing v2 and v3
layouts. The toy itself remains a singles game. Run the `ctypes_omc1` CTest for five offline
lineups and the private-room receipts. It checks the packet signatures and receipt IDs against
the frozen traces, with vouchers verified separately.

What it shows: two separately written builds of one game agree on the match contract alone.

- `toy2 make` writes the same bytes as `toy make` (with `TOY2_BUILD=toy`, the build name in the record),
  and `toy2 replay` with `OMC_PROOF=1` the same bytes as `toy replay`.
- The conformance kit passes it as it passes the C toy: 15 of 15.
- Live, the C toy and toy2 play each other with either one hosting: every checkpoint equal, and both sides
  end with the same complete signed receipt. Changed on purpose (`TOY2_BUG=1`), toy2 is caught at the first
  checkpoint after the change: desync, void receipt on both sides, no crash.

## Build

Python 3.8 or newer, a C compiler and CMake. From the repository root:

```
cmake -S examples/toy2 -B examples/toy2/build
cmake --build examples/toy2/build --config Release
```

That makes, in `examples/toy2/build` (`build/Release` with Visual Studio): `omcshared` (libomc as a
shared library, which `toy2.py` loads), `ctoy` (the C toy, able to host as well as join), `omc` (the kit)
and `toy` (the C toy's own adapter). On Windows run `toy2.cmd` where these lines say `toy2.py`.
`ctest --test-dir examples/toy2/build -C Release` plays one 10-second ctoy match on this computer
(`ctoy host ... | ctoy join - ...`, `join -` reading the host's CODE line); run it after building with a new
compiler, mingw included. The top-level ctest cross-builds all of this with mingw when it is installed.

## Run

```
cd examples/toy2
build/toy make match.omr 42 1800                 # a 30-second match between two bots
build/omc kit ./toy2.py match.omr --frames 300   # the conformance kit
./live.sh                                        # four live matches over loopback, results in build/live
```

`toy2.py` takes the kit's commands (`replay`, `join`, `fp`), `make`, and `host`:

```
toy2.py host <in.omr> <out.omr> [--udp-port n] [--public a.b.c.d:port] [--code-file f]
toy2.py join <code> <in.omr> <port> <out.omr>
```

`ctoy` takes the same `host` and `join`. Each side plays its port's inputs from `in.omr` (the host port 0,
the guest the port it is given, 1) and the match ends on the record's last checkpoint. Each writes
`out.omr`, `out.omr.receipt` when the match was signed, and one line:

```
END result, 60 checkpoints equal, receipt complete <receipt id>
```

Exit 0 means a result both sides agreed on.

## Two machines, by join code

Both machines build as above and make the same match (it is deterministic, so no file needs copying):

```
build/toy make match.omr 42 1800
```

Machine A hosts the C toy on a fixed UDP port; it prints `CODE <join code>`:

```
build/ctoy host match.omr a.omr --udp-port 7400
```

Machine B joins with toy2 (on Windows: `toy2.cmd join ...`):

```
python3 toy2.py join <join code> match.omr 1 b.omr
```

Then the other way round: `python3 toy2.py host match.omr a.omr --udp-port 7400` on A and
`build/ctoy join <join code> match.omr 1 b.omr` on B. Pass: both END lines say `result`, the same number of
checkpoints equal (60), and the same receipt id.

The join code carries A's own addresses, so it works on one network. Over Tailscale or a forwarded port add
`--public <A's address>:7400` to `host`. The host's firewall has to let UDP 7400 in. Hosting by join code gets no
hole punch and no relay: only the joiner sends first, so a host behind a router that drops unasked-for packets can't be
reached. Matchmade play (`omc_udp_probe`, `omc_udp_peers`, `omc_udp_relay`; `examples/meet.c`) has both and needs no
open port (follow-up in `matchmaker/README.md`, Not done).
