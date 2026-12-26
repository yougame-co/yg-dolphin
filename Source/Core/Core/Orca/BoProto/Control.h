// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <picojson.h>

#include "BrawlOnline/Rollback/PeerData.h"
#include "Core/Orca/BoProto/Checksum.h"
#include "Core/Orca/BoProto/Types.h"

namespace Gprb::Session
{
struct LinkRoundTrip;
}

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
  std::string skin{};  // Optional cosmetic IDs. The setup key uses the stock costume.
};

struct MatchSetup
{
  std::uint32_t game = 0;
  std::uint16_t stage = 0xffff, asl = 0;
  std::array<std::optional<Selection>, 4> players{};
  picojson::value restore;  // validated by the core before reaching SESSION
  bool teams = false, team_colors = false;
};

constexpr int RECOVERY_WINDOW = 240;
// Her 0.2.59 CD_RESEND and STATE_KEEPALIVE (GameplaySession.cpp, bug report #817): an unchanged
// countdown message is sent again after CD_RESEND, an unchanged state after STATE_KEEPALIVE once
// its two repeats went (countdown, start barrier and match).
constexpr std::chrono::milliseconds CD_RESEND{50};
constexpr std::chrono::milliseconds STATE_KEEPALIVE{500};
struct RecoveryFrame
{
  Checksum state;
  std::uint32_t remaining = 0;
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
  // Her profiles (Normal, Aggressive, Smooth): the delay is picked at each game's start from the
  // measured round trip (PickInputDelay, Delay::SettingInputDelay at delay_level -1/0/1) instead of
  // input_delay. ResolveDelay sets these from her [Online] InputDelay setting.
  bool auto_delay = false;
  int delay_level = 0;
  int delay_setting = 0;  // the setting they came from, for logs
  // The Ranked or room-set host waits for GameSetup's strikes. No decision yet means wait.
  std::function<std::optional<std::pair<std::uint16_t, std::uint16_t>>(std::uint32_t)> set_stage;
  std::function<picojson::value(int, const RecoveryFrame*)> restore;
  std::function<bool()> ignore_quality_ping;
  bool suggestions = true;  // advertise when the backend accepts S packets
  bool links_only = false;  // transport probe without a playable lobby
};

// Her setting's meaning for this machine's delay: frames as set (her -3 is 0 frames; 1-9 frames, in
// every mode) or a profile (0 Normal, -1 Aggressive, -2 Smooth). ORCA_BO_DELAY (one digit) wins.
void ResolveDelay(ControlOptions& options, int setting, std::string_view env_fixed);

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
  bool reports_behind = false, ready = false, left = false;
  std::string leave_reason;
  std::optional<Gprb::PeerData::SssCursorValues> cursor;
  std::chrono::microseconds cursor_at{};
};

bool ValidSplits(std::span<const TeamSplit> splits);

struct Roster
{
  unsigned ports = 0;
  int decider = -1;  // Twos joiners learn the host from its state.
  bool teams = false;
  const char* error = nullptr;
};

Roster MatchRoster(const MatchFound& match);

// Singles, Twos and rooms share the same setup and barriers.
// The ticket supplies the designated playing host in rooms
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
  void SetRtt(int port, double milliseconds);
  bool PeerAnswered() const;
  std::uint8_t SetupError() const;
  std::uint8_t Ports() const;
  const TeamSplit* TwosTeams() const;
  // Duel quality uses the sole peer on first runs, excluding rollback passes.
  bool CheckQuality(int frame, std::chrono::microseconds now, double ping, int late);
  bool PoorStart() const;
  std::optional<Gprb::PeerData::QualityCause> QualityAbort() const;
  Gprb::Session::LinkRoundTrip FirstPings() const;
  void MarkDeparted(int port);
  void SetExtra(picojson::object extra);
  const picojson::object& PeerExtra(int port) const;
  const Selection* PlayerLock(int port) const;
  void SetWinner(std::uint8_t winner, std::uint8_t pickers);
  std::uint8_t StagePickers() const;
  void Recover(int first, std::vector<RecoveryFrame> frames);
  bool SuggestionsEnabled() const;
  const PeerStatus& Remote(int port) const;
  const MatchSetup& Setup() const;
  const GameStart& CurrentGame() const;
  const ControlOptions& Options() const;
  // At a game's start: with auto_delay, sets the game's input delay from the control channel's
  // round trip as her client does (Delay::SettingInputDelay); returns the delay. `rtt_ms` gets the
  // round trip it used (-1: not measured, or a fixed delay).
  // Orca uses her base ping rule only and passes zero engine_frames.
  int PickInputDelay(double* rtt_ms = nullptr, int engine_frames = 0);
  // At a game's start: her [Online] InputDelay `setting` (re-read each game) and ORCA_BO_DELAY
  // (`env_fixed`, one digit, wins) decide fixed frames or a profile (ResolveDelay).
  void SetDelaySetting(int setting, std::string_view env_fixed);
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
