# Virtual-clock correctness pairs

Use the POSIX adapter with a recorded two-player match. Set `OMC_ORCA`, `OMC_DISC`,
`OMC_CARD` and `OMC_LAUNCHER` as described in [adapter.sh](../adapter.sh).
Use a local NoGUI build with the Null backend and a recording known to work with it.
From the repository root, with a new output directory, run

```sh
python3 -B Tools/orca/omc/vclock/run_pair.py match.omr results --ports 0 1 \
  --delay 5 --jitter 3 --loss-ppm 20000 --seed 34
```

The runner sets `YG_VCLOCK=1` and `YG_VCLOCK_PORT` for both children. It starts one
loopback relay, gives each seat its own user folder through the adapter, and keeps
both output records and adapter logs. The timer includes startup and shutdown.
Success requires both processes and the relay to exit cleanly, with both seats
reporting an agreed libomc result and full checkpoint coverage through the
source recording's final checkpoint. An incomplete match, a missing peer or a
desync fails the run. Only the exact value `1` selects this path. The virtual
session requires a recorded host/join pair, bypasses matchmaking and signing,
and fails closed if the relay cannot be reached.

## Measuring throughput

Each seat logs its backend settings and a `virtual timing` line. Timing starts
when both seats are ready and ends at the result. The runner's elapsed time
also includes boot, menus and shutdown. CPU usage counts all process threads,
so one fully occupied core is 100%. Emulated fps includes rollback passes.
Divide the forward count by wall seconds for game progress in frames per second.

First-pass and rerun times cover execution between frame boundaries. Exchange
time includes the wait for the other seat, loopback I/O, relay work and packet
delivery, summed across updates and divided by forward frames. The remaining
wall time includes snapshot saves, loads and session work. CoreTiming sleep is
a separate counter and can overlap a pass. The override count flags forward
frames that ended with the temporary throttle override off.

The relay reports mean delivery time from receipt of both submissions through
both replies. Its process CPU time also includes reading the submissions. These
averages cover ticks from both seats being ready through their final linger.

## Timing model

* The session owns a rational clock (Orca uses 60000/1001 Hz). DS or N64 adapters
  can supply their own rate. With pacing enabled the libomc driver uses
  `host.session_clock_us` for updates and packets on an `omc_drv_link`. Each exchange submits both seats' previous sends,
  including empty batches. The relay processes seat 0 then seat 1, commits one
  tick, and returns all packets due then, ordered by delivery tick and sequence.
  One-way delay is `max(1, delay + uniform integer jitter)` frames. Loss is in
  parts per million. Keep the seed, profile and Python version with the run.
* A session update advances time even when prediction stalls. A rollback replays
  at the same timestamp. Both seats finish their countdown before either feeds
  its first input. The earlier result continues to pump until both seats have
  completed their one-second virtual linger.
* The session uses the same clock for sends, arrivals, retries, RTT and phase.
  TimeTrim and CatchUp adjust a virtual schedule without sleeping or changing
  the barrier rate. Host profiling and socket watchdogs still measure real time.
  The emulated CPU clock, guest hashes, rollback ring and confirmation rules
  retain their usual behavior.
* This tests deterministic agreement under frame-based delay, jitter and loss.
  Keep real-time coverage for OS scheduling, drift, sub-frame input suggestions,
  early rollback during a throttle wait, audio/video pacing and real UDP.

## Standalone checks

These tests build the vendored libomc and the same virtual transport as Orca.
They need no game files. Run from the repository root.

```sh
cmake -S Tools/orca/omc/vclock -B build-vclock -G Ninja -DCMAKE_BUILD_TYPE=Release
(cd build-vclock && nice -n 15 ninja -j6)
ctest --test-dir build-vclock -V
```

The two-process test runs a synthetic game for 7,200 frames. It compares all
240 confirmed hashes with an independent simulation, repeats the seeded network
profile, and injects a known disagreement at frame 90. Its elapsed time cannot
be used to estimate emulator throughput.

With the GoogleTest submodule present, the same project also builds `test_mesh`.
For an archive checkout, set `-DOMC_GTEST_DIR=/path/to/googletest` to use a local
checkout. The `mesh` test runs three and four peers over the actual OMC1 room
adapter with in-memory direct links and a virtual clock. A session double
authenticates each stream and simulates a single silent pair.
No emulator, account, remote service or recording is needed.
