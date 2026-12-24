# BO protocol checks

Configure from the repo root in an x64 Visual Studio developer shell with the gtest, xxHash, fmt,
zlib-ng and ENet submodules populated. This builds no emulator, session driver or guest code.

```powershell
cmake -S Tools/orca/bo-proto-tests -B build-bp -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-bp --parallel
$env:BO_GOLDEN_DIR = $SanitizedCaptureRoot
.\build-bp\bo-proto-tests.exe --gtest_filter=BoProto*
```

The golden test reads only `packets.jsonl` under room, direct, unranked, rematch and leave.
Without that environment variable it skips. The traces expose fields and decompressed pads.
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
  frame including delay pads. A false result means a gap or a full queue. Send all datagrams
  from Flush(now_ms, advantage, bundles, health), including on stalled ticks. Flush handles
  input retransmission, cumulative acknowledgement and network-health pings and echoes.
