# The playback check

Two builds are the same game when one replays the other's recordings exactly. The gameplay fingerprint
is only a name tag; the recordings are the proof.

```
omc kit <adapter> --playback <folder> [--build "My Dolphin 1.2"] [--tag <64 hex> | --game <game folder>] [--out <folder>]
```

The kit starts the adapter once with `replay` (docs/HARNESS.md) for every `.omr` in the folder (not
below it; only plain file names, since they go on a command line), compares what comes back, and writes `<out>/playback.json` (default `omc-kit/`). The name tag
(this build's gameplay fingerprint) is `--tag`, else computed from `--game` (brawl-pplus@0), else the
`fingerprint` this build wrote into its replays when they all agree. With none, `"proves"` is false.
Exit 0 = `"proves": true`.
A re-recording's SETP is the setup the run applied (after start values), never one it built and didn't use.

**The self-test step.** Before it queues, a build (or its launcher) reads its own playback.json and calls
`omc_playback_check(json, len, its_fingerprint_hex, why, cap)`: 1 when the file proves for this build,
else 0 with one line saying why (no result, no name_tag, another build's, or not passed). The Dolphin
kit's `SelfTest` does this from `<data_dir>/Playback/playback.json`.

**Re-scoring without replaying.** When the scoring changes (or a recording in the set turns out to be junk),
judge an earlier run's replays again without starting the game:

```
omc kit --rescore <folder> --out <that run's out folder> [--build "My Dolphin 1.2"] [--tag <64 hex> | --game <game folder>]
```

It reads the same folder of recordings and the `replay<n>.omr` (plus `.skip` and `.files`) the earlier
`--playback` run left in `--out`, and writes `<out>/playback.json` again; the run's `adapter.log` is kept.
Each recording finds its own replay, never by position: by its sha256 in `<out>/replays.tsv` (which
`--playback` writes since 12-08), or, for an earlier run, by content (the replay whose inputs equal the
recording's over the frames both hold). The recordings folder may have changed since the run: a recording
with no replay of its own is a skip, "not one of the earlier run's recordings", and one that two different
replays fit is a skip too. Replay those.
Pass the same `--build` and `--tag` as that run (with neither, the tag comes from the replays, as above).
To keep the old result, copy `<out>` first and re-score the copy. A replay that isn't there counts as
"no record came back" (a skip).

A program that replays on its own calls the library instead: `omc/playback.h` (`omc_playback_new`,
`omc_playback_add` per recording, `omc_playback_opened`, `omc_playback_json`).

## When a recording passes, fails or is skipped

Each recording is judged alone. **Fail means one thing:** a start L1, checkpoint or proof row the replay
reached differs from the recording's. Every failure has a `first_diff`.

**Pass:** the start L1 came back equal, every checkpoint up to the recording's last input came back equal,
and every proof row both records have up to there is equal. Checkpoints and proof rows past the last
recorded input are not expected (the recording kept going on inputs it didn't keep, as a stall vector
does), so they are never judged, equal or not: the row says so in `note`, e.g. `"43 checkpoints past the
last input not checked"`.

**Skip**, with a `why`, for everything else, none of which says the two builds differ:

- `recording unreadable`: not an `.omr`, or truncated. A junk file in a pool's set never keeps a build out.
- another profile or mode, or the build refused it (`<out.omr>.skip`).
- nothing came back (`no record came back`, or the adapter's exit: hung, didn't start, exited with n).
- the replay stopped early: `20 of 26 checkpoints came back` counts only checkpoints up to the last input.
- no start L1 or no checkpoints in the recording, none up to its last input, or no start L1 came back.

`"proves": true` only when at least one recording passed, none failed, and `name_tag` is a
fingerprint (64 lower-case hex, not all zeros). Zero passed
proves nothing, and a result without the build's tag can't be matched to a build.

## playback.json, version 1

```json
{
  "omc_playback": 1,
  "omc": "0.1.0+c5b071c762",            // the library that ran the check
  "profile": "brawl-pplus@0",
  "mode": "1v1",
  "build": "My Dolphin 1.2",             // --build
  "name_tag": "dc86...",                 // this build's fingerprint; "" or zeros = unknown, proves false
  "ran_at": "2026-12-08T14:00:00Z",
  "recordings": [
    {"file": "fox-marth.omr", "omr": "<sha256 of the file>", "from_build": "Brawl Online v0.2.15",
     "from_name_tag": "dc86...", "frames": 2057, "checkpoints": 69, "result": "pass"},
    {"file": "b.omr", "omr": "...", "from_build": "...", "from_name_tag": "...", "frames": 3362,
     "checkpoints": 113, "result": "fail",
     "first_diff": {"frame": 1410, "field": "p1.x", "want": "42c80000", "got": "42c80001"}},
    {"file": "stall.omr", "...": "...", "frames": 780, "checkpoints": 69, "result": "pass",
     "note": "43 checkpoints past the last input not checked"},
    {"file": "c.omr", "...": "...", "result": "skip", "why": "recorded in another mode"}
  ],
  "passed": 1, "failed": 1, "skipped": 1,
  "proves": false,
  "coverage": {"frames": 2057, "items": [
    {"item": "character:07", "recordings": 1},
    {"item": "mode-rules:b72c06b36220b2df", "recordings": 1},
    {"item": "mode:1v1", "recordings": 1},
    {"item": "port-count:2", "recordings": 1},
    {"item": "stage:00", "recordings": 1}
  ]},
  "files_opened": ["pf/stage/melee/STGBATTLEFIELD.pac"]
}
```

- `first_diff.field`: a proof column name, `checkpoint` (only checkpoints differ: want/got are the L1s),
  or `start`. Values are hex, as stored, their first 64 bytes. `want`/`got` may be null when that side has no value.
- `coverage` counts only passing recordings. `recordings` is how many of them had the item. Items for
  brawl-pplus@0: `mode:`, `mode-rules:` (rule set, hazards, items and every code-menu value, hashed),
  `stage:`, `character:` (game ids, hex), `port-count:`, `cpu`. Other profiles give `mode:` only so far.
- `note` (added 2026-12-08): on a pass, what wasn't judged (checkpoints past the last input). Absent when
  there is nothing to say.
- `files_opened`: files the build opened while it replayed, relative to its game folder, sorted, from
  the adapter's optional `<out.omr>.files` lists (docs/HARNESS.md). `null` = the adapter doesn't report
  opens. Files that never show up here feed the "never read" hint for the fingerprint.
- New fields are only ever added; a reader ignores ones it doesn't know.

## Two builds as equal

A reader takes a result as "build B plays build A's game" when `proves` is true and the recordings'
`from_name_tag` is A's tag while `name_tag` is B's. Coverage says how far that goes: a result with only
`port-count:2` says nothing about doubles.

## Reading many results: omc table

```
omc table <playback.json>... [--json out.json] [--from-index index.tsv]
```

Each playback.json is one build ("on") replaying recordings from other builds ("from"). `omc table` reads
several and prints one row per from → on pair: passed, failed, skipped, the first difference
(`field@frame (file)` of the pair's first failing recording, or its `why`), the coverage item count, and a
verdict: `DIFFERENT` (a recording failed with a `first_diff`: a real difference), else `SAME` (passed > 0)
or `UNPROVEN`. A fail with only a `why` (the adapter exited, the recording didn't read) proves nothing,
so it counts in failed but never makes a pair DIFFERENT; the first real difference names the pair.
Then a matrix: rows = from, columns = on, cells = verdict and passed/total.

- "from" is each recording's `from_build`, else `from_name_tag`, else `?`; "on" is `build`, else `name_tag`,
  else the file name. Two files for the same build add up.
- `--from-index index.tsv` names "from" by the build that made each recording: a recordings folder's
  index (tab-separated, a header row, then `file`, `recording_build`, ... with `file` relative to the index).
  A recording whose `omr` (its SHA-256) matches a listed file takes that row's build, cut at its first
  ` (`; the rest keep the header's name. Headers carry a coarse build ("orca"), so without an index every
  Orca recording is one row.
- Coverage is the file's whole `coverage.items` count; the file doesn't split it by from.
- `--json` writes `{"omc_table": 1, "rows": [{"from", "on", "passed", "failed", "skipped", "first_diff":
  {"file", "field", "frame"} | null, "differences", "coverage_items", "verdict"}]}`.
- Exit 0 when every pair is `SAME`, 1 otherwise (or no recordings at all), 2 when a file can't be read.
