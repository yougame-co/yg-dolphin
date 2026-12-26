// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Core/Orca/BoProto/Types.h"

namespace Orca::BoProto
{
using InitBlock = std::array<std::uint8_t, 32>;
using TaskOrder = std::vector<std::vector<std::string>>;
using Buttons = std::array<std::uint16_t, 4>;

struct SyncBlock
{
  std::array<std::uint8_t, 24> game_frame{};
  std::uint32_t app = 0;
  std::array<std::uint32_t, 3> rng{};
  std::uint32_t serial = 0;
  std::optional<std::array<std::uint32_t, 4>> start_pos;

  // GameStart::sync_block = frame bytes, then BE app, rng[3], serial, optional start_pos[4].
  std::vector<std::uint8_t> Bytes() const;
  SyncBlock MergeInto(const SyncBlock& local) const;
};

struct Selection
{
  std::uint8_t kind = 0xff, costume = 0, css = 0xff, team = 0xff;
  std::uint16_t stage = 0xffff;  // 0xfffe pending, 0xffff no pick
  std::uint16_t asl = 0;
  bool asl_high = false;
  bool ready = true;
  std::array<std::uint8_t, 0x3c> pv{};
  std::array<std::uint8_t, 0xd0> px{};
};

struct MatchSetup
{
  std::uint32_t game = 0;
  std::uint16_t stage = 0xffff, asl = 0;
  std::array<std::optional<Selection>, 4> players{};
};

struct ControlOptions
{
  std::optional<std::uint32_t> host_seed;  // reproducible runs, otherwise draw once
  std::vector<std::uint16_t> stages;       // get-ticket-resp order
  std::optional<bool> anyone_picks;        // defaults to true for Direct
  bool alternate_stages = false;
  std::string selections = "{}";  // local matchmaking selections JSON
  std::string game = "RSBE01";
  int input_delay = 2;
  bool suggestions = true;  // advertise when the backend accepts S packets
};

struct DesyncParts
{
  std::array<std::uint32_t, 3> rng{};
  std::uint32_t fighters_crc = 0;
  std::array<std::array<std::uint32_t, 6>, 4> fighters{};
  struct Calls
  {
    std::uint32_t frame, count;
    bool first_run;
    std::vector<std::array<std::uint32_t, 8>> calls;
  };
  std::vector<Calls> history;
};

struct ControlEvent
{
  enum class Kind
  {
    SetupDecided,   // write Setup() to SESSION, use CurrentGame().rng_words at match load
    SyncReady,      // joiner: apply Sync().MergeInto(local) and Tasks(), then call SyncApplied()
    BarrierPassed,  // start countdown and transport handshake
    GameStart,      // frame 120, run rollback frame zero
    SetupMismatch,
    PeerLeft,
    Desync,
    GameEnd,
    NextGame,
    Timeout
  };
  Kind kind;
  GameStart game;
  GameEnd end;
  std::string reason;
};

struct PeerStatus
{
  bool bundles = false, small_pieces = false, suggestions = false, behind = false;
  double slow = 0;
};

// One non-ranked, two-seat session. The ticket supplies is_host (room creator in rooms)
// and port numbers. The caller authenticates the sender endpoint before passing a C/F body.
// All calls are on the scheduler thread. Tick after local changes / received batches and
// on the monotonic timer, including while stalled at a barrier. Drain outputs after each tick.
class Control
{
public:
  explicit Control(const MatchFound& match, ControlOptions options = {});
  ~Control();
  bool Receive(int port, std::string_view json);
  void Tick(std::chrono::microseconds now);
  std::vector<std::string> TakeMessages();
  std::vector<ControlEvent> TakeEvents();

  bool LockIn(int port, Selection selection);
  void SetCursor(std::optional<std::array<int, 4>> cursor);
  void SetPerformance(bool behind, double slow_fps);
  void SetRtt(double milliseconds);
  bool SuggestionsEnabled() const;
  const PeerStatus& Remote() const;
  const MatchSetup& Setup() const;
  const GameStart& CurrentGame() const;
  // Retry on nullopt (waiting for this game's host init). Write returned bytes before load.
  std::optional<InitBlock> Init(InitBlock local);
  bool SetupReady(std::span<const std::uint8_t> key, std::uint16_t hold, std::uint8_t ports,
                  SyncBlock sync = {}, TaskOrder tasks = {});
  const SyncBlock& Sync() const;
  const TaskOrder& Tasks() const;
  void SyncApplied();
  Buttons Holds() const;
  unsigned HoldsUntil() const;
  // PadRules::last_countdown for NormalizePads, excluding controller-type and fixed hold bits.
  Buttons LastCountdown() const;
  // At loop top before guest frame fc+1. Nullopt stalls for the host. Includes fixed holds.
  std::optional<Buttons> Countdown(unsigned fc, std::uint16_t buttons);
  void AtStart(bool transport_synced);  // at frame 120, repeat as the handshake progresses
  // Pass confirmed rollback frames only. If Scheduler owns the tail, its Ended callback can
  // supply GameSet(set_frame, winner) or Quit(set_frame), then Advance(end.end_frame).
  void GameSet(int frame, int winner_slot);
  void Quit(int frame);  // in-game quit, same tail as game set
  void Advance(int frame);
  void Leave(std::string_view reason = {});  // stop the connection immediately
  void Desync(int frame, const DesyncParts* parts = nullptr);

private:
  struct State;
  std::unique_ptr<State> m;
};
}  // namespace Orca::BoProto
