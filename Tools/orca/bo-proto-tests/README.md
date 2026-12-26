# BO protocol checks

Configure from the repo root in an x64 Visual Studio developer shell with the gtest, xxHash, fmt,
zlib-ng and ENet submodules populated. This builds no emulator, session driver or guest code.

```powershell
cmake -S Tools/orca/bo-proto-tests -B build-bp -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-bp --parallel
$env:BO_GOLDEN_DIR = $SanitizedCaptureRoot
.\build-bp\bo-proto-tests.exe --gtest_filter=BoProto*:BoRoomPrivacy.*
```

The golden tests read only `packets.jsonl` under room, direct, unranked, rematch, leave and 2v2.
The Twos checks replay four barrier perspectives, countdown and SessionHealth on all 12 links.
Run the full suite with `ctest --test-dir build-bp --output-on-failure` to include them.
Twos, party practice and three- or four-player rooms (FFA or teams) are enabled by default.
Set `ORCA_BO_4P=0` to disable them. The current Ranked search (mode 0) admits two players.
`BoScenario.FfaRoomsReachGameSetWithTheSamePlacements` runs sparse and full FFA rooms
through game end with virtual datagrams, scripted pads and synthetic fighter results.
The standalone scenarios use injected tickets, clocks and datagrams and need no switch.
Without BO_GOLDEN_DIR the fixture tests skip. The traces expose fields and decompressed pads.
The test independently rebuilds the binary reference bytes as the capture verifier does, checks
the decoded pads, and compares each re-encoding. It splits control JSON by the recorded piece
lengths and replays its original arrival order. No pcap or real login is needed.

## Stand-in probe

For a serverless loopback check run these in separate terminals on one test PC. Append
`--script` to both for a simulated room barrier using the host fixture.

```powershell
.\build-bp\bo-match-probe.exe --peer 47551 127.0.0.1 47552
.\build-bp\bo-match-probe.exe --peer 47552 127.0.0.1 47551
```

For the isolated stand-in owner, with a stock test seat hosting the private room, run

```powershell
.\build-bp\bo-match-probe.exe $Mm $TestLogin 3 $RoomCode 47522
```

Use the private server IPv4 address and a disposable test profile path. Mode 2 takes the
other seat's Direct code. Mode 1 takes `-`. The local UDP port is optional. A final optional
IPv4 argument overrides the LAN address advertised to the peer for a test forwarder.
The probe uses the captured Project+ build identifier and the fixture's two-player selections.
If assigned host, it needs BO_GOLDEN_DIR to supply the corresponding slot-zero setup and task
blocks. As a joiner it validates the host's setup hash from the host's own key. It never compares
emulated game state. MATCHED means an assignment (a synthetic one in --peer mode). SYNCED means
the GekkoNet exchange completed. Neither establishes gameplay compatibility.

## Engine integration

- Compile Wire and Mm with the pinned BO core headers, GekkoLib include and thirdparty roots,
  GEKKONET_STATIC, GEKKONET_NO_ASIO and BRAWL_ONLINE_APP_VERSION from the pin. Link PeerData,
  picojson, fmt, ENet and mbedcrypto. The standalone target supplies ORCA_ENGINE_VERSION.
  The engine reads Mod::EngineVersion().
- On the matchmaking worker call Mm::Client::Find, then ConnectPeers with its returned match.
  Keep the client alive for Send, Receive and PumpOnline. Assignment provides the stage options.
  Use the engine's resolved game key or GameBuildKey with the boot bytes and a card reader.
- Use Wire::Decode on each received payload. Deliver Control::json or Reassembler::Add results
  to session control. Echo Ping with pong set. Use EncodeControl with the same id for repeated
  identical copies and advance first. Use the peer's small-piece capability.
- Create one Wire::Sync per remote per game with the same NewMagic() result. At countdown,
  send each message returned by Poll and Receive as a single Gameplay datagram. Times are
  monotonic milliseconds. Construct Wire::Queue(local_magic, sync.RemoteMagic()) on sync.
- For every Gameplay packet, pass Queue::Receive's advancing InputAck and SessionHealth events
  to Scheduler::ReceiveAck and ReceiveHealth. Handle disconnects and echoed NetworkHealth.
  Pass Drain's start_frame and pads to Scheduler::ReceiveInputs. Push each consecutive local
  frame including delay pads. A gap or frame overflow fails the push. Singles also fail when 128
  unacknowledged inputs are pending. With three or more players, pass `trim_history=true` to
  retain the newest 128 inputs per link without advancing its ACK. Send all datagrams
  from Flush(now_ms, advantage, bundles, health), including on stalled ticks. Flush handles
  input retransmission, cumulative acknowledgement and network-health pings and echoes.

## Game plugin

The core and the SD overlay must track the same BO release. In 0.2.54 the plugin recognizes the
two visibility bits together as INVITE, clears the top window, and delays stock removal until
the fighter has finished entering and the GO operator reaches state 4. BoProto writes the gone
flag immediately. A delay in the transport would move that signal on rollback.

In 0.2.57 the plugin reads `layout.finalSmashGuard` at offset 0x140. Only Combo Mode sets it.
The guard blocks status 0x116 from a taunt when the fighter lacks a Final Smash. Other moves
can still use that status, including Cobalt's landing action.

In 0.2.58, returning from stage select adds the stage and ASL to the pending START
selection for that game. Check a loser-picks room with Zero Suit Samus. Hold shield on
START, release it to pick the stage, and confirm the next game keeps Zero Suit Samus.

Build `game-code/PPOnline/PPOnline.rel` with the pinned BO tree's `game-code/build.sh` and its
BrawlHeaders submodule. Set `LC_ALL=C`: Make links the files in the order the locale sorts their
names, and another order gives another file. In the same run rebuild the release before and compare
its SHA-256 first; only then use the new file.

Run the following on Linux against that tree. It compiles the plugin's stock-removal decision with synthetic game memory and tests entrance, countdown, GO, rollback,
quit and zero-stock restore. It needs a C++17 compiler and no game image.

```sh
python3 Tools/orca/bo-proto-tests/check-plugin-go.py "$BO_SOURCE/game-code"
```

Use `tools/sdcard/fat32.py` from the same tree to write the packed plugin to
`Project+/pf/plugins/PPOnline.rel` on a copy of the unmodified Project+ 3.2.1b card. Flush and
check the filesystem, then generate the overlay from the original and the copy.

```sh
python3 Tools/orca/make-card-overlay.py "$BASE_CARD" "$COPY" Data/Sys/Orca/BrawlOnline/card-overlay.bin
```

The same overlay applies to 0.2.76 (`0174e76fa5`) and 0.2.77 (`41240e3622`, client.yml run 219).
Both releases have identical input trees for `game-code` (`280bcb51d5f2cfb8865d084964902fde64327fca`)
and `tools` (`b5fc6ba6526a90bd1fb22fb97f442503b7e8c794`).

For 41240e3622 the base SHA-256 is `c0bb317ac40e50ab5fb30b0af42cfa292226088c7c8c016b330417dcf5c7043a`.
The Linux build of the packed plugin has SHA-256
`7f7b7eb2d2358d4e5ec7b2ed9ce491b778c3290b7961ecfa56575965a00b5d4c`.
The 1320-sector overlay has SHA-256
`cc7f927eb5de36f0f193827b23819dbcffa6c6276d11607480cdfc1f68760132`.
Applying it to the base must reproduce the copy byte for byte, with SHA-256
`4f3d6e3ebe02bdc46e899fbc890cd9925162e90fb1660bc88dfe5f8d0f665b8a`.
