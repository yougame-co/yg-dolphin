# Dolphin rollback on a fork's state ring

Call `OmcKit::Install(options, ring)` before boot patches. It copies the callback
table and attaches the kit. Supply `save` and exactly one of `load` or
`slots_back` plus `load_back`. If you set `resim_begin`, supply `resim_set` too.
Check for false on an incomplete table or replacement during a match.
Custom engines can keep `UseRollbackPort`.

## Stock Dolphin (no state ring)

Use [stock_ring.cpp](../kits/dolphin/examples/stock_ring.cpp) for the Project+ v3.2.1b
buffer API. Copy its includes and put the body of `namespace State` after the private
helpers in `Core/State.cpp`. Forward-declare `namespace OmcKit { struct Options; }`
in `Core/State.h` and declare `bool InstallOmc(const OmcKit::Options&);` and
`bool IsOmcResimulating();` inside `State`. Call `::State::InstallOmc(options)`
instead of `Attach`. Each slot reuses a synchronous, uncompressed whole-machine
buffer. Keep the host FP guard and load permission check. Skip file jobs, compression,
undo and user slots. Budget for eight full states or lower `max_states`.

**x64 JIT.** An ordinary load inside HLE is unsafe here. `JitInterface::DoState`
calls `ClearCache()` on read and destroys the code the hook must return to.
The kit sets `pc` and `npc` to the boundary before saving and only loads a pending
correction there. It neither unwinds the JIT nor changes Dolphin's cache clear.
Thread `bool from_hle = false` from `LoadFromBuffer` through `State::DoState` to
`PowerPCManager::DoState` (default in its header). Pass `true` only for rollback.
Replace the final JIT call in that fork with

```cpp
if (from_hle && p.IsReadMode())
  m_system.GetJitInterface().ClearSafe();  // invalidate blocks, keep generated code
else
  m_system.GetJitInterface().DoState(p);
```

If the fork lacks an equivalent safe path, use delay mode until it has one.
Test an actual correction on JIT for return, registers and timing. Mocks only
check the adapter.

## Slots and failures

- `max_states = 0` accepts seven predicted frames (nine slots). A positive cap gives
  `clamp(max_states - 2, 0, 7)`. One or two disable rollback. At the first match
  frame allocate `depth + 2` slots in `begin(depth)` or the subsequent optional
  `expand(depth + 2)`. Eight slots give depth six. Release them in `end()`.
- Direct `load(uint32_t)` uses absolute frame tags valid for this match only.
  `save(int64_t)` gets the same nonnegative IDs, sometimes sparse or repeated.
  Replace repeats. The kit skips duplicate saves until a run or restore. Indexing
  by frame modulo capacity works within that frame window. Always check the tag.
- Only `load_back` rings get an extra `save(untagged)` (default `-1`) before
  `slots_back(frame)`. Look up the newest matching tag after that push. Return
  a distance of at least one and below any declared cap, or -1 on a miss.
- `save` returns void. Invalidate a failed slot (zero bytes here). Load only the
  saved byte count. The kit checks optional `has(frame)` before either load path.
  A miss, invalid distance or failed load makes it leave the match.

## Replay and timing

`resim_begin` runs once before the first load in a batch. `resim_set(true)`
marks each replayed frame. A normal run, failed batch or teardown calls
`resim_set(false)`. The kit does not mute or hide frames. Use the example's
`State::IsOmcResimulating()` to drop mixer submissions (e.g. `PushSamples` in
`AudioCommon::SendAIBuffer`) and skip host display in `Presenter::Present`.
Carry the flag with queued video work. Keep DSP, GPU and FIFO emulation running.
Omitting these output gates can repeat sound or show rewinds.

Keep Dolphin's video and hardware serialization. Project+ runs video state inline
or via a blocking GPU event in dual-core mode. Start without a separate flush.
If your serializer races GPU work, synchronize it before capture and restore.
P+ can request `RunGpuAtFrameBoundary()` when available. The kit provides no
unconditional GPU barrier.

After each successful load the kit calls the optional `reset_pacing` for the
fork's throttle. Omit it when CoreTiming already calls `ResetThrottle` on read,
as Project+ does. Otherwise call the fork's equivalent of `ResetThrottleToNow()`
in that callback. The kit's live deadline stays separate. With `honours_pacing`
it sleeps only for new live frames. Bypass the fork limiter while `OwnsPacing()`.

## What stays in each fork

- [Orca](../kits/dolphin/examples/orca_ring.cpp) constructs RingPort, latches neutral
  pads at the actual run frame, chooses when online play is enabled and identifies its build.
  Its optional FIFO flush needs access to private GPU scheduling state.
- [Brawl Online](../kits/dolphin/examples/bo_ring.cpp) toggles whole-machine saves.
  The kit reserves the newest slot with NO_TAG, then resolves the absolute tag through
  SlotsBackForTag. Subtracting frame numbers would miss sparse saves and repeated tags.
  Eight slots allow six predicted frames.
- [Brawlback](../kits/dolphin/examples/bb_ring.cpp) wraps SnapshotRing with the host
  floating-point mode and supplies its audio, rendering and throttle reset calls.

## Wiring and projected added lines

Count every added fork line, including includes, comments, blanks and replacement
lines. Exclude tests and Externals/omc. These estimates use the supplied patches
and the complete example files, compiled against signature stubs in the
[Dolphin tests](../tests/dolphin_find). Full fork builds remain unverified.

| Fork | Example | CMake | Boot, declarations and teardown | HLE | Pad | Other | Total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Orca | 44 | 7 | 4 | 5 | 3 | 3 boundary + 6 menu + 21 FIFO | **93** |
| Brawl Online | 26 | 8 | 4 | 8 | 3 | 0 | **49** |
| Brawlback | 48 | 5 | 6 | 7 | 3 | 4 SI + 4 Qt | **77** |

Use the [standard HLE table](../kits/dolphin/README.md) and call
`OmcKit::PatchHooks(system)` after fork patches, including BO's early exit.
The kit drives P+'s `0x80017504` even without a fork hook. It chains an existing
one after its own. Only a profile without a boundary address needs the fork to
call `OmcKit::FrameBoundary()` once per frame. In `HandleMoviePadStatus` after
`SetPolledDevice()` and before fork overrides, use
`if (OmcKit::Pad(device_number, pad_status)) return;` for both pad paths.

Install on `EmuThread` before `CBoot::BootUp`. Scope-guard `OmcKit::Detach()`
there on failure and normal exit, after CPU hooks stop and before video or hardware
teardown. Skip installation and gate patches with `OmcKit::Attached()` when
NetPlay or achievements hardcore mode forbids loads. Orca routes Casual to
`OmcKitMenu::Search("unranked")` when Find is available. Its CMake uses the
kit's YouGame headers with OMC_KIT_YG_CLIENT off. Without the flush Orca is 72 lines.
Brawlback includes `OmcKitSeat.h` and calls `OmcKit::SeatPorts()` first in SI
UpdateDevices. This borrows an empty port 2 for the current run through search
and play, preserves a connected pad and restores the prior setting after three
idle seconds. The projection omits Brawlback's test-launcher stderr tee.
