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

## N-seat (OMC1)

The POSIX harness boots one local NoGUI process and a fresh user directory per
machine. All use Null video, no audio and the same read-only disc and SD card.
One loopback relay commits the clock after every machine submits, including
when stalled. In mesh mode a one-byte envelope routes each datagram. The relay
replaces the destination with the sending socket's index. The simulation still
authenticates the OMC1 packet. The unaddressed pair protocol is unchanged.

Use a separate **test build** with `ORCA_VCLOCK_TEST=ON`. It includes a fixture
issuer, local delegations and a signed roster. The adapter also sets
`YOUGAME_AGENT_TEST=1` and `YG_VCLOCK=1`. The test has no finder, site, launcher
identity or receipt upload. The fixture runs the normal v4 HELLO, setup,
barrier, rollback, checkpoint, signature and receipt verification paths.
Production builds omit the signer and the two-port OMC1 exception.

From a checkout with dependencies populated, these are the a test system commands.
The directories below are local. Change the three asset paths and the executable path
as needed. Use fresh output directories for each run.

```sh
cd ~/agent-work/the project-n
export PATH="$HOME/agent-cmake/cmake-4.4.4-macos-universal/CMake.app/Contents/bin:$HOME/agent-the project/tools:/usr/bin:/bin:/usr/sbin:/sbin"
W="$HOME/agent-work/omc-n-build"
G="$HOME/agent-work/crossplay-matrix"
nice -n 15 cmake -S . -B "$W/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 -DENABLE_QT=OFF -DENABLE_NOGUI=ON -DORCA_MACOS_BUNDLE=ON \
  -DENABLE_TESTS=ON -DENABLE_CCACHE=OFF -DUSE_SYSTEM_LIBS=OFF -DUSE_SYSTEM_ICONV=ON \
  -DENCODE_FRAMEDUMPS=OFF -DENABLE_LLVM=OFF -DENABLE_ANALYTICS=OFF -DENABLE_AUTOUPDATE=OFF \
  -DUSE_DISCORD_PRESENCE=OFF -DUSE_RETRO_ACHIEVEMENTS=OFF -DUSE_MGBA=OFF -DUSE_UPNP=OFF \
  -DENABLE_VULKAN=OFF -DENABLE_CLI_TOOL=OFF -DUSE_SANITIZERS=OFF -DORCA_BO_LIVE=OFF \
  -DORCA_BRAWL_ONLINE=OFF -DORCA_VCLOCK_TEST=ON -DFETCHCONTENT_FULLY_DISCONNECTED=ON
nice -n 15 ninja -j6 -C "$W/build" dolphin-nogui
mkdir -p "$W/home" "$W/logs"
orca_check() {
  env -i HOME="$W/home" PATH=/usr/bin:/bin:/usr/sbin:/sbin ORCA_NO_LOCAL_INPUT=1 \
    OMC_ORCA="$W/build/Binaries/Orca.app/Contents/MacOS/Orca" OMC_DISC="$G/disc/brawl-rev2.wbfs" \
    OMC_CARD="$G/pp/sd.raw" OMC_LAUNCHER="$G/pp/Project+ Netplay Launcher.dol" \
    OMC_LOGS="$W/logs" nice -n 15 python3 -B "$@"
}
V=Tools/orca/omc/vclock
orca_check "$V/run_mesh.py" "$W/proof/row1" --lineup 1+1 --compare-omc0 \
  --delay 3 --jitter 2 --loss-ppm 10000 --seed 17
for lineup in 2+2 2+1+1 4x1; do
  for seed in 17 34; do
    orca_check "$V/run_mesh.py" "$W/proof/$lineup-$seed" --lineup "$lineup" \
      --delay 3 --jitter 2 --loss-ppm 10000 --seed "$seed" || exit 1
  done
done
orca_check "$V/run_mesh.py" "$W/proof/drop" --lineup 4x1 --drop-peer 2@210 \
  --delay 3 --jitter 2 --loss-ppm 10000 --seed 17
orca_check "$V/run_pair.py" ../the project/pair/host/last.omr "$W/proof/pair" --ports 0 1 \
  --delay 3 --jitter 2 --loss-ppm 10000 --seed 17
```

The lineups assign ports in order. For four fighters, ports 0 and 1 form one
team and 2 and 3 the other. All play on Battlefield with fixed characters.
The seed selects the game RNG, network sequence and per-port movement and
button script. Local input delay is zero. The scripted match ends at
`--last-frame` (default 360), using actual stocks and damage at that boundary.
It covers frames 120 through 360 inclusive by default, with nine signed
checkpoints at intervals of 30. The script boundary takes the place
of a natural KO or time limit.

Each protocol directory contains the adapter logs and a report per machine.
A replay replaces speculative L1 hashes before comparison. Each emulator checks
the confirmed pad bytes against the script, the final result, every recorded
checkpoint and every peer's agreement count. The runner compares every frame
and the verified binary receipts byte for byte. `--compare-omc0` repeats the
same 1+1 script through OMC0 using an in-memory input record and checks both
traces. Only OMC1 signs. Any missing report, failed process, timeout, desync
or incomplete agreement fails the run.

`--drop-peer K@FRAME` isolates machine K (zero based) after that gameplay frame
while it continues to exchange clock ticks. The session detects the silent
links. Every machine, including K, must emit exactly one `matchVoid` and no
receipt. K must time out a remote link and at least one survivor must time out
K. Other survivors may receive a propagated void. The void header records the
seat, local cut, last finalized frame, culprit peer and OMC link state.

All reports must identify room `vclock`, revision 1. Each void trace includes
the recorded pad bytes and L1 hash of every finalized frame, plus the recorded
hash at each checkpoint. The runner reconstructs the inputs from the seed,
checks each checkpoint against its frame and compares every pair of traces
through their shared final frame. A missing prefix or process fails the run.
