# Rollback region files

A builtin module can set `Engine::Manifest::rollback_regions` to the id of a file
under `Data/Sys/Orca/Rollback/<id>.json`. Leaving it empty keeps whole-machine saves.
The id is local to the snapshot implementation and does not change the compatibility key.

Use [the schema](../mods/rollback-regions.schema.json) and
`Rollback::RegionFile::Validate(json)` for static validation. The shared schema
checks types, keys and bounds. The C++ validator checks the remaining layout rules.
Write addresses, instruction words and the two numbers in a fixed range as
`0x` strings. Use JSON integers for byte offsets, strides, counts and other sizes.

- `range` adds a fixed span, optionally labeled.
- `table` scans records from `first` through `count - 1`. Names are NUL-terminated
  ASCII. `match: "all"` requires each name exactly once. Use `"present"` for games
  that allocate only some named pools. At least one name must match and a duplicate
  match fails. `removeNames` cuts holes in the combined set.
- `modules` follows the list head stored at `at`. The file declares the record
  layout, section layout, executable flag mask and traversal limits. Only data
  and BSS sections enter the set.
- `pointer` reads a pointer at `base`, then reads a pointer at the current address
  plus each successive `path` offset. Select one of a fixed `size` with optional
  `offset` and `repeat`, an `array` of address and size fields, or a `sizeFromU32`
  slice of length `count * times + plus`.

The reader copies guest-order bytes. Only cached MEM1 and MEM2 spans are supported.
All additions are unioned before subtracting `remove` and the named holes.
The ring applies `exclude` separately for its partial-granule masks.

## Integration

Live Orca ? Orca matches try the active module's region file once, before the
first input snapshot. Pending I/O, a missing or invalid description, or failure
to arm tracking keeps the session on whole saves. Set `YG_REGION_MODE=0` to
force whole saves. Both modes use the same gameplay checkpoints.

On the CPU thread at the start barrier, after pending I/O has settled, call
`auto regions = Rollback::RegionFile::ResolveActive(system, &error);`.
This checks the module id, disc, revision, profile frame hook and live instruction.
On success pass `regions->set` and `regions->exclude` to `RegionRing::Begin`.
On failure log `error` and keep whole-machine saves. The offline OMC replay harness
uses this path with `YG_REGION_MODE=1`. Set `YG_REGION_RUNS` to override the
resolver with a labeled file in tests. Set `YG_REGION_VERIFY=1` with `YG_BENCH=1`
to check the restored bytes and the subsequent re-run independently. The harness
starts both snapshot modes at gameplay when the frame threshold precedes it.

## Region audio

Both switches default to 1 for a running region port. Whole-machine snapshots
and sessions that fall back to them leave audio unchanged.

- `YG_REGION_AUDIO_PAUSE=0` disables the DMA hold. With the hold enabled,
  the mixer keeps samples that arrive during re-runs. The match log compares
  held periods with elapsed re-run ticks, carrying fractional periods between bursts.
- `YG_REGION_SOUND_DEDUPE=0` disables nw4r hooks. To opt a game in, declare
  `audio.nw4r` with an address and expected instruction word for each of
  `waveAlloc`, `seqAlloc`, `streamAlloc`, `setupAttach` and `stop`. The allocation
  sites must be relative branch-and-link instructions. The adapter requires
  the nw4r register and object layout used by Brawl. It checks all five sites
  together before installing any hook. A raw `.runs` override has no hook table.
  Each match logs re-attached, stopped and gone counts. Gone includes finished
  and recycled pool objects. Unmatched streams keep playing.

## Reference check

From the repository root, run `python Tools/orca/rollback/from-bo-set.py` to
regenerate the pinned set. The converter also accepts a source path and an
output path. Use `python Tools/orca/rollback/from-bo-set.py --pplus` to regenerate the P+ variant.
It adds the DOL .sdata word at 0x8059C66C (r13 - 0x7DB4). The guest's
`gfTask::updateId` loads it at 0x8002DB20, stores the increment at 0x8002DB2C
and assigns the old ID with bit 31 set to task + 0x28 at 0x8002DB30.
This is separate from the constructor's counter at 0x8059C668. Leaving the
update counter live across a rollback changed P1 damage in the replay proof.

The companion layout provides the offsets absent from the original
JSON. Keep it in sync with the source resolver when updating the set.

Run `python -B Tools/orca/rollback/check-fixture.py <directory-containing-analyze.py>`
and the UnitTests executable with `--gtest_filter=OrcaRegionFile.*`.
The sparse guest image reconstructs dynamic records from labeled spans. It tests
resolution against the reference implementation without redistributing game RAM.

For a replay comparison, `YG_REGION_DUMP=<path>` writes once after the first
successful omc start barrier. Compare the entire ff.omr dump with
[the reference](../../../Source/UnitTests/Core/Orca/Rollback/gp-v29-f1159.runs).
The converter stores the fixture's provenance comment and the checksum of its
LF-normalized body in the optional reference field. Only an exact body match
uses that comment. Other layouts get the active region id and barrier name.
The dump preserves declaration order for exclusions. The API returns both vectors
sorted and merged.
