# BO offline rollback timing

Build the non-live dolphin-nogui target. On the timing host use a fresh directory for
the report. This entry point takes over YG_BENCH only when YG_BO_TAPE is set. It uses
OMC_REPLAY for the stage, fighter selection, seeds and countdown. The recorded BO inputs
start on game frame 120, with A on port 0 and B on port 1. Choose a matching two-port
setup to reproduce a match. A different setup measures cost only.

```sh
python3 Tools/orca/bo-tape/convert.py "$BO_GOLDEN_DIR/room/packets.jsonl" room.bin
python3 Tools/orca/bo-tape/run.py "$ENGINE" "$SETUP_OMR" room.bin "$DISC" "$SD" "$DOL" report --depth 3
```

Use one sanitized game per file. Conversion takes the common prefix of both seats, checks
redundant inputs and rejects gaps. A binary tape is two 64-byte gfPadStatus values per
frame in wire order, starting with frame zero, with the delay fill included. Keep tapes,
game assets and reports out of git.

The runner launches two muted, headless processes in sequence, uncapped, with YG_SNAPTIME
enabled and YG_RERUN_HIDE set to 0 then 1. Each saves through RingPort (window 7, copy on
write). Starting at tape frame 300 it loads the requested depth every 60 new frames.
The BO tape summary includes load and intermediate saves in the burst, ending at the
boundary after the final re-run. Diag passes separates guest work and boundary time for
first runs, drawn re-runs and hidden re-runs. The last re-run always draws in the guest.
Null video removes host display costs. Compare only like configurations. This benchmark
measures rollback cost and does not check stock synchronization.

The runner rejects short runs and checks that Diag recorded the expected number of
drawn and hidden re-runs. At depth one the sole re-run always draws, even with hiding
enabled. Run `python3 -B -m unittest -v` in this directory for the offline converter
and report checks.
