# BO real-time sync legs

Run in a **non-interactive Windows SSH session** on one non-performance fleet PC under
its lease. Use a fresh output directory. The script checks the existing fleet net-cut
before starting, every 15 seconds and before the long leg. It requires six active outbound
rules, the specified stand-in as the only exception (TCP 8080 and UDP 43113), enabled
firewall profiles and enough time before auto-restore. It makes no firewall changes.
Allow at least 12 minutes on both the cut and the stand-in. Never use a live build.

Stage the following test-only files outside git. Use the m2c stock 0.2.53 kit and
the same stand-in roster as the isolated matchmaking server.

* The kit root contains `stock253/Dolphin.exe` and its dependencies, `sd.raw`,
  `Project+ Netplay Launcher.dol`, and the original `m2c/pc` files `A-pad.txt`,
  `B-tape.json` and `nsim/ppharness/{__init__,netsim,_platform}.py`.
* The kit's `standin` directory contains only disposable stand-in profiles named
  `ora.user.json`, `orb.user.json`, `sta.user.json`, `stb.user.json`, `spa.user.json`
  and `spb.user.json`. Four pairs need two more unique stand-in profiles named
  `p4a.user.json` and `p4b.user.json`. Never use player profiles.
* Use the unpacked non-live engine and the expected executable SHA-256 values from
  its build and the stock kit. Set the paths and stand-in IPv4 in the calling job.

From the repo root, one invocation per build and failure case in the cross-play matrix:

```powershell
py -3 Tools/orca/bo-legs/run.py --kit $kit --engine $exe --disc $wbfs --server $standin --engine-sha $orcaSha --stock-sha $stockSha --output $run --pairs 3 --netsim 60 8 1 --long 135
```

The three netsim numbers are round-trip delay in ms, round-trip jitter in ms and
per-direction packet loss in percent. Use `--netsim 0 0 0` for a clean relay.
Short legs run concurrently for 90 seconds after both seats report running. One
135-second leg follows in a new directory, reusing the first pair's profiles and
ports only after all short legs stop. The long leg must be at least 120 seconds.
UDP ports start at `--port 47521`, two per pair. Each stock harness listens on
TCP at its own UDP port plus 100.

The relay compares SessionHealth CRCs emitted by both clients **before** injecting
loss. A leg needs contiguous equal frame numbers starting at zero, no conflicting
retransmits, no early exit or desync, and at least 50 compared frames per second.
The progress floor catches stalled pairs. Each leg prints exactly one final
`PASS ... CRC n/n` or `FAIL ... CRC n/m` line and keeps numeric checkpoints and
its verdict. Temporary user directories are removed. The process exits nonzero
for any failed leg or rejected preflight. A preflight rejection launches no seats.

For offline checks, run `py -3 -B -m unittest -v` from this directory with the kit's
`nsim` directory on PYTHONPATH. The optional relay check uses six loopback sockets
and synthetic packets. It does not launch either engine.
