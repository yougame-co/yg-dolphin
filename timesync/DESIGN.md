# Time sync V2 for Orca's OMC0 scheduler: research and design note

Sources: Orca `example-branch` at 5d2e4b452c (paths below are under `Source/Core/Core`), BO 0.2.63 at 9e3d7a67 in `bo-src`. In the BO column, a bare `:NNNN` is `core/src/Rollback/GameplaySession.cpp`, `CoreTiming.cpp` is `dolphin/Source/Core/Core/CoreTiming.cpp`, and GekkoLib is `dolphin/Source/Core/Core/Brawlback/include/gekkonet/GekkoLib`. The data are the five 12-18 a test system tape pairs at 130 ms / delay 2 in `counterfactual/causes/data/s1..s5`. Analysis and simulator scripts are in `timesync/sim` (Python 3.13, standard library only). No Orca code was changed and no BO build was run.

## Diagnosis in five lines

1. Orca's receiver gets ahead mainly because of its pacing, not its estimator. A rollback run at the frame boundary (about 70% of jobs) shifts that seat's whole schedule by the full rerun time: median 7.0 ms at depth 2, 10.0 ms at depth 3, 15.4 ms at depth 4. The debt is repaid at only 2 to 4 ms per frame, so 63% of all frames are repaying. The peer is "receiver ahead" for that whole time.
2. TimeTrim then corrects toward a stale reference. Its `frames_ahead` tracks the true lead best 20 to 30 frames late (r = 0.79 to 0.91 on seeds 1 to 4; seed 5's stalls decorrelate it, r = 0.17). It closes the whole estimated gap in each 30-frame window (deadbeat gain), and it holds each correction for 30 frames. Of 2,005 non-zero windows, 46% pushed the wrong way over the window they applied to, and 33% were set while the true |lead| was under 2 ms. The low-passed lead oscillates with a period of about 3 to 4 s (autocorrelation −0.23 to −0.37 at 90 to 120 frames).
3. BoProto's small phase is not evidence for BO's controller. With its clock corrections switched off ("fixed"), its |lead| is still only 0.3 to 1.7 ms. Its virtual absolute deadline absorbs reruns, the way BO's paced-sleep rerun and resume-at-due pacing do. After a depth-3 rerun, BoProto is back within 0.3 ms in 2 frames. Orca is still 4.4 ms behind after 6 frames, and 14.9 ms behind after a depth-4 rerun.
4. At delay 2, phase only trades 3-deep corrections against 4+ corrections. With 57 to 73 ms transport and the third decision 66.7 ms after the send, a phase offset below about 10 ms mostly moves 3-deep jobs from one seat to the other. A 4+ job needs the receiver to be at least about 10 ms ahead, so the 4+ count grows convexly with large excursions.
5. That is where the study's +706 comes from. Removing all phase also removes a useful "yield": a seat hit by a burst of input changes reruns, falls behind and gains margin for the rest of the burst. Changes are bursty per sender (P(another change 2 to 5 frames later) is 0.26 to 0.31, against a base rate of 0.224) and uncorrelated across senders. In my model, removing CatchUp's shift reproduces the study's result: 3+ +686 and 4+ −470.

## 1. Side-by-side controllers

| | Orca (OMC0, 2 seats) | BO (GekkoNet and GameplaySession) |
|---|---|---|
| Local input | Estimated peer frame "now": `r_frame + (now − r_at + rtt/2)/T` (Omc/OMC0/session.c:1072–1075). `r_frame` and `r_at` come from the newest INPUT header and its receive time (session.c:797). | Integer advantage: `current − last_received + delay (+bias)` once per new local input frame (GekkoLib/src/game_session.cpp:794; bias at GameplaySession.cpp:5021). |
| Remote input | The peer's `adv` in SYNC every 166 ms (session.c:33, 231–238, 826), so 10 to 14 frames stale. | The peer's advantage on every input ack (game_session.cpp:764; backend.cpp:1033). |
| RTT / one-way | RTT EWMA with gain 1/8 from SYNC echoes (session.c:822–835). The one-way estimate rtt/2 is part of the phase estimate. | Not used by the controller. Only the slow-peer target uses ping and jitter (GameplaySession.cpp:7403). |
| Filter | Own side: EWMA 1/30 per first run (session.c:1075). Peer: sample and hold. `(adv − p_adv)/2` (session.c:1460). | 26-sample boxcar on both sides, then `(avg_local − avg_remote)/2` (backend.h:47; backend.cpp:1374–1391). |
| Cadence | Every 30 first runs (Omc/Live.cpp:2762–2773, 2979; TimeTrim.h:34). | Every 30 frames (GameplaySession.cpp:7349, 7485–7527). |
| Deadband | Symmetric ±500 µs (TimeTrim.h:36). | Asymmetric, −250 µs to +8,000 µs: the ahead side waits until it is 8 ms ahead (:7495). |
| Gain | Each side takes half of the excess within one window, which closes 100% of the estimated gap per 30 frames (TimeTrim.h:53). | Proportional, full cap at a 3-frame error (:7498–7500), about 10% of the gap per 30 frames. |
| Caps | +0.5% slower, −1% faster (TimeTrim.h:39–40). A speed-up is dropped on any frame more than 4 ms late (Rollback/SessionPort.cpp:336–346). | Speed factor +0.5% / −1% (:7350), always applied (:9864). |
| Large gap | The ahead seat skips an advance if its lead is over 2 frames, at most once per 30 frames (session.c:1079–1081). | Behind by more than T + 10 ms: up to 3 catch-up frames that skip the wait, 5 frames apart, after frame 120 (:7509–7526; CoreTiming.cpp:551). Before frame 120 the ahead side waits up to 5 frames every 30 (HardTimeSync, :8090). After that it never waits. Slow-peer following (:7425). |
| Rerun time | CatchUp measures lateness at the rerun's end against the forward frame's own start. If that exceeds 2 ms, the whole schedule moves later by the full amount and is repaid at 2 to 4 ms per frame, at most 100 ms owed (SessionPort.cpp:427–445; Rollback/CatchUp.h:28–71). An early rollback inside the paced wait is used only if the input arrives in time (SessionPort.cpp:42–80). | The rerun starts inside the paced sleep, ending it early by depth × measured burst cost + 1 ms (:5460). After a burst the timeline resumes at its due time, and any overrun comes out of slack or is caught up by the throttle (CoreTiming.cpp:499–536). |
| Target vs delay | Target phase is 0. The input delay is not in the estimate; both seats use the same fixed delay. | Each advantage includes its own delay (game_session.cpp:761–764), so the target is equal rollback exposure and a higher-delay seat runs behind by the difference. |

## 2. Why Orca's receiver gets ahead (tapes, 5 pairs, after frame 563)

| Measure | Orca | BoProto | BoProto with no clock control |
|---|---|---|---|
| Mean \|lead\| per seed, ms | 5.2–14.6 | 0.4–3.1 | 0.3–1.7 |
| p90 \|lead\| per seed, ms | 11.5–23.5 | 0.5–5.2 | 0.5–5.1 |
| Lead change after a depth-3 rerun, at 1 / 2 / 6 frames, ms | −4.3 / −4.1 / −4.4 | −2.0 / −0.3 / −0.3 | |
| Same, after a depth-4 rerun | −13.0 / −13.6 / −14.9 | −13.3 / −8.8 / −4.9 | |
| Schedule shift, boundary rerun (depth 2 / 3 / 4), median | 7.0 / 10.0 / 15.4 ms in ≥98% of cases | none (absolute deadline) | |
| Schedule shift, early rerun (depth 1–2 / 3 / 4) | shifts in 2–5% / 54% / 98% | | |
| Non-zero controller windows; wrong sign over the window | 2,005; 46% | 161; 22% | 0 |

Things I looked for and did not find. Clock drift: both seats share one host clock. Sign errors: the trim sign is right at the moment it is set in 65% of windows. Asymmetric targets: the mean lead is about 0 on every seed. The problem is slow reaction combined with deadbeat gain, an oscillation of about 3 to 4 s, and correcting toward the extrapolated peer frame rather than the input margin that actually decides rollback depth.

## 3. Proposed controller: `ORCA_TIMESYNC_V2`

V2 is one controller for the OMC0 two-seat path. It owns every per-frame pacing adjustment: it replaces TimeTrim, the 2-frame wait at session.c:1081, and CatchUp's repayment rule. It is pacing only, so game state is unchanged.

| Part | Specification |
|---|---|
| Measurement | Once per first run, at the point where `adv` is computed now (session.c:1072): `a = cur − (next[1] − 1) + delay`, in whole frames. That is how far this seat's simulation leads the newest contiguous remote input. It uses no RTT and no extrapolation. Own schedule debt `D` (CatchUp owed) is read locally. |
| Exchange | Each seat sends its 32-sample mean of `a` in the SYNC slot (session.c:235) every 10 frames. This happens only when both seats set a new HELLO feature bit, next to FEAT_SUGGEST. |
| Filter | 32-sample boxcar on each side: `e = (Ā_local − Ā_peer)/2 × T` ms. Positive means this seat is ahead. |
| Rate trim (every 30 first runs) | Dead zone −0.25 ms ≤ e ≤ +8 ms. Outside it the stretch is proportional, reaching its cap at a 3-frame error: faster up to 1% when behind, slower up to 0.5% when ahead. It is applied to all 30 frames, including late ones. |
| Large lag | If e < −(T + 10 ms), the behind seat schedules up to 3 one-frame advances of the throttle reference or virtual due, spaced at least 5 frames apart, never in the first 120 frames. The ahead seat never stalls. The prediction window stays the hard limit. |
| Debt ceiling (per frame) | CatchUp's shift is kept, because it provides the yield. Debt above KEEP = 1 frame (16.7 ms) is repaid at half the excess per frame, on top of the 2 ms step. KEEP is the one tuning knob along the 3+/4+ frontier. |
| Kill switch | `ORCA_TIMESYNC_V2=0` (the default until proven) runs today's code: TimeTrim, CatchUp and the 2-frame wait. The feature bit makes a mixed pair fall back to V1. Optional `ORCA_TIMESYNC_V2_KEEP_MS` is for tuning only. |

Why V2 should not create the +706. Idealized alignment erased every offset, including the small rerun shifts that give a burst-receiving seat extra margin. V2 leaves the ahead seat alone below 8 ms and keeps every shift up to one frame, so it acts only in the range where 4+ becomes possible. A full re-alignment (the "anchor" row below) adds 3+ jobs. V2 does not.

## Expected effect (closed-loop model, 5 seeds, relative only)

The model in `timesync/sim/sim.py` drives two seats from the tapes' input changes, per-input transport and measured pass, load and forward costs, with early reruns and CatchUp as in the source. Its baseline gives 6,201 3+ and 1,015 4+, against 6,381 and 727 measured: 4+ is overstated by about 40%, but the per-seed order matches. Excess passes = Σ(depth − 2), the work that drives p99.

| Arm | 3+ | 4+ | Excess passes | p90 \|lead\|, ms |
|---|---:|---:|---:|---:|
| Orca baseline | 6,201 | 1,015 | 8,186 | 20.7 |
| TimeTrim off | 6,367 | 1,594 | – | 25.5 |
| Anchor (no rerun shift, like idealized alignment) | 6,887 | 545 | – | 16.1 |
| BO-like controller with Orca's CatchUp | 6,082 | 933 | 7,992 | 19.4 |
| **V2, KEEP 1 frame** | **6,179 (−0.4%)** | **612 (−40%)** | **7,795 (−4.8%)** | 16.0 |
| V2, KEEP 12 ms | 6,309 (+1.7%) | 395 (−61%) | 7,698 (−6.0%) | 12.5 |
| V2 without large-lag advances, KEEP 10 ms | 6,405 | 595 | 8,297 | 23.0 |

In the model, 4+ falls on every seed (85/134/75/154/164 against 135/178/106/319/277). The large-lag advance and the debt ceiling do almost all of the work. The proportional trim alone changes little (V2 trim only: 6,087 / 1,028).

**Confidence.** Medium that 4+ falls by 30 to 60%. Low to medium that the total 3+ count moves by more than ±2%, in either direction. Total 3+ cannot fall much at delay 2: 88% of it goes only with delay 3.

## Risks

- **Display.** Advances and faster repayment of large debt show short frames after deep reruns, which already hitch. Present-interval p99 must be a guard metric.
- **Model limits.** No suggestions, one packet per decision, transport held per input, no display model, a single jitter seed. Seeds 4 and 5 supply most of the 4+ count (503 of 727 measured), so a few heavy sessions can swing the result.
- **Wire format.** The SYNC field changes meaning under the feature bit. A mixed-build pair must fall back, and a test has to cover that.
- **Speed.** A behind seat that never catches up, such as a slow PC, will keep advancing every 5 frames. Keep the existing slow-pace verdict, and cap advances at 3 per lag episode.

## Plan to prove it

1. **State.** Run the uncapped virtual-clock test (`Tools/orca/omc/vclock`, `run_pair.py`) with V2=0 and V2=1. Checkpoints must be bit-identical, 248/248 plus the tape hash chunk, on all 5 seeds. With V2=0, the pacing log must match today byte for byte. Add unit tests in the style of TimeTrimTest.cpp and CatchUpTest.cpp for the dead zone, advance spacing, debt ceiling and feature-bit fallback.
2. **Counterfactual.** Re-record `counterfactual/causes` (`record2.py 1–5`, then `measure.py`, `effects.py`, `summary.py`) at 130/2 with V2=1. Pass: 4+ ≤ 60% of baseline, excess passes lower, 3+ no higher than baseline + 2%, reconstructed p99 and present p99 no worse. If 3+ must strictly fall, fall back to KEEP = 1 frame, the setting at −0.4% 3+ in the model.
3. **Real rerun.** Run the the project netsim harness on a test system in Best-performance mode at 100/2 and 130/2: Orca×Orca with V2=0 and V2=1 against BO×BO, 5 trials each. That means local offline netsim builds only, no brawlonline.net and no live online play. Report deep corrections by depth, phase SD, present p99 and desyncs, which must be 0.
