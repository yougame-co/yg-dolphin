// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <climits>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>

#include "Core/Omc/PadSampler.h"
#include "Core/Orca/BoProto/Checksum.h"
#include "Core/Orca/BoProto/Control.h"
#include "Core/Orca/BoProto/Mm.h"
#include "Core/Orca/BoProto/Pads.h"
#include "Core/Orca/BoProto/Suggest.h"
#include "Core/Orca/BoProto/TimeSync.h"
#include "Core/Orca/BoProto/Wire.h"

namespace Orca::BoProto
{
class Scheduler;
using Health = Wire::SessionHealth;

// Owns the per-game handshake, queues and session messages. The punched client
// stays with the caller after ConnectPeers. Only serialized raw UDP sends
// may run off this thread. The socket adapter synchronizes destination changes.
class Transport
{
public:
  using SendPacket = std::function<bool(int, const Wire::Bytes&)>;
  using NextPacket = std::function<std::optional<Mm::Client::Packet>()>;
  Transport(Control& control, const MatchFound& match, Mm::Client& client);
  Transport(Control& control, const MatchFound& match, SendPacket send, NextPacket receive,
            Mm::Rebind* rebind = nullptr);

  ~Transport();

  // Poll even at barriers. BeginGame at BarrierPassed, AtStart(Synced()) at 119.
  bool Poll(TimeSync::Clock::time_point now, Scheduler* scheduler = nullptr);
  // In the throttle's paced sleep: take arrived packets and the peers' inputs, nothing else. A
  // failure is kept for the next Poll to report.
  void PollInputs(TimeSync::Clock::time_point now, Scheduler& scheduler);
  void BeginGame(std::uint16_t magic = Wire::NewMagic());
  void EndGame();
  // Final local exit, including shutdown after cancellation. Keep the socket
  // alive through the last disconnect retry in the transport destructor.
  void Leave(std::string_view reason = {});
  std::optional<int> PeerDesync() const { return m_peer_desync; }
  bool HeardPeer() const;
  std::uint8_t Unheard() const;
  std::optional<int> SilentPeer() const { return m_silent_peer; }
  bool RemoteReady() const;
  void Cancel() { m_cancelled = true; }
  bool Synced() const;
  bool Departed(int slot) const;
  bool AnyDeparture() const;
  std::optional<int> DisconnectHold() const;
  std::vector<ControlEvent> TakeEvents();
  void SendControl();
  bool Push(int frame, const Pad& input);
  void ConfigureSender(Suggest::Sender& sender) const;
  void SendSuggestion(int port, const Wire::SuggestionBytes& packet);
  bool Flush(int port, std::int8_t advantage, std::optional<Health> health);
  LinkTiming Timing() const;
  Control& Session() { return m_control; }
  // Why Poll last returned false (empty: it has not, or the socket or a cancel ended it).
  const std::string& EndReason() const { return m_end_reason; }

private:
  // The actor's last contiguous real input can still rise during the hold.
  // Agreement and notification are independent for each surviving recipient.
  struct Departure
  {
    std::uint64_t raised_ms = 0, next_claim_ms = 0, next_disconnect_ms = 0;
    int retries = 0;
    std::array<int, 4> claimed{-1, -1, -1, -1}, sent{-1, -1, -1, -1};
  };
  struct Link
  {
    Peer peer;
    bool ready = false;
    bool heard = false;
    std::uint64_t last_packet_ms = 0;
    double control_rtt = 0;
    std::optional<Wire::Sync> sync;
    std::optional<Wire::Queue> queue;
    // Input deadline baseline, with bounded pause and prediction-limit grace.
    std::optional<std::uint64_t> last_input_ms;
    bool pause_granted = false;
    std::deque<double> rtt;
    double ping = 0;
    double jitter = 0;
    int handle = -1;
    std::deque<Pad> history;
    std::optional<Departure> departure;
    int last = -1;  // end of history, including any undrained claim
    int supplied = -1;
  };
  void Send(int slot, const Wire::Bytes& bytes);
  bool Receive(const Mm::Client::Packet& packet, Scheduler* scheduler);
  void RecordRtt(Link& link, double ms);
  bool Drop(int slot, Scheduler* scheduler, bool timeout = false);
  bool Claim(int source, const Wire::DisconnectClaim& claim, Scheduler& scheduler);
  void RetryDepartures();
  bool PollLinks(Scheduler& scheduler);
  void Remember(Link& link, std::span<const Pad> pads);
  // Take queued inputs up to the scheduler's horizon.
  void DrainInputs(Link& link, int slot, Scheduler& scheduler);
  void ReceiveControl(int slot, const std::string& text);
  Control& m_control;
  std::mutex m_send_lock;
  SendPacket m_send;
  std::uint64_t m_lost_sends = 0;
  TimeSync::Clock::time_point m_next_loss_log{};
  NextPacket m_receive;
  Mm::Client* m_client = nullptr;
  Mm::Rebind* m_rebind = nullptr;
  std::array<std::optional<Link>, 4> m_links;
  std::uint16_t m_magic = 0;
  std::uint64_t m_ms = 0;
  std::uint64_t m_next_ping = 0;
  std::optional<int> m_peer_desync, m_silent_peer;
  bool m_initial_health = false;
  bool m_use_claims = false;
  bool m_sleep_poll = false;
  std::optional<std::uint64_t> m_first_poll_ms, m_last_game_poll_ms;
  std::atomic<bool> m_cancelled = false;
  bool m_failed = false;
  std::string m_end_reason;
  Wire::Reassembler m_fragments;
  std::uint32_t m_id = 0;
  std::size_t m_piece = 0;
  std::string m_last;
  std::vector<ControlEvent> m_events;
  std::thread m_disconnects;
};

// Counters for logs, from the first frame of the game. Totals only grow.
struct SchedulerStats
{
  int frames = 0;          // first runs
  int rollbacks = 0;
  int resimulated = 0;     // re-run frames
  int max_depth = 0;
  int waited_frames = 0;   // first runs that waited for a peer first
  int late_frames = 0;     // the machine missed its schedule
  int advances = 0;        // catch-up frames
  int delay = 0;
  double frames_ahead = 0;
  double speed = 1;
  bool following = false;
  double peer_fps = 0;
  double avg_local = 0, avg_remote = 0;  // the averaged advantages behind frames_ahead
  int catch_up_left = 0;
  double rollback_ms = 0, rollback_ms_max = 0;  // load + re-runs, wall time
  double burst_ms_per_frame = 0;
  bool suggest_local = false;
  std::uint8_t suggestion_ports = 0;  // active remotes advertising sg:1
  Suggest::SenderStats sent{};
  Suggest::ReceiverStats received{};
  // What reached us from the peers: inputs taken in order and acks of ours, and when the first of
  // each came (ms after this game's first update; -1: none yet).
  int peer_inputs = 0, peer_acks = 0;
  double first_input_ms = -1, first_ack_ms = -1;
  // Her start-of-match hard sync (HardTimeSync): holds taken and their time.
  int hard_syncs = 0;
  double hard_sync_ms = 0;
  int min_ack = -1;  // newest local frame acknowledged by every surviving peer
  // SessionHealth: the peers' per-frame state CRCs compared with ours, and how many were equal.
  struct PeerHealth
  {
    int compared = 0, equal = 0;
    int input = -1, ack = -1;
    bool remote = false, departed = false, bundles = false, small_pieces = false;
    bool suggestions = false;
    std::uint64_t received_suggestions = 0;
  };
  std::array<PeerHealth, 4> peer_health{};
  int health_compared = 0, health_equal = 0, last_health_frame = -1;
};

// Captured with game set, so a rollback also restores the timeout ruling.
struct LedgeGrabs
{
  std::array<std::uint32_t, 4> counts{};
  std::uint8_t limit = 0;
  std::uint8_t over = 0;
};

struct Outcome
{
  GameEnd end;
  std::uint32_t guest_frame;
  int set_frame;
  bool quit;
  int mismatch;
  bool final_before_leave = false;
  bool quit_left = false;
  // Ports already gone (departed in-game) on the final game set frame, which every survivor
  // applied the same way: with final_before_leave, these ports are left out of everyone's report.
  std::uint8_t gone_at_set = 0;
  LedgeGrabs ledge{};
};

PadRules RulesForGame(const Control& control, std::uint8_t ports);

struct Observation
{
  Checksum checksum;
  bool game_set = false;
  bool quit = false;
  bool tie = false;
  bool scene_set = false;
  int winner = -1;
  std::uint32_t remaining = 0;
  bool sampled = true;  // A missing SessionHealth sample is distinct from CRC32 zero.
  LedgeGrabs ledge{};
  bool local_quit = false;  // pause-screen quit that removes only this fighter
};

struct IMachine
{
  virtual ~IMachine() = default;
  virtual bool Save(int frame) = 0;
  virtual bool Load(int frame) = 0;
  virtual Observation Observe() = 0;
  virtual void ResolveTimeout(Observation&) {}
  virtual Pad Sample() = 0;
  // Opt in only on an early wake. Keep the forward pad context until Sample(), across loads.
  virtual std::optional<TimeSync::Clock::time_point> DeferSample() { return {}; }
  virtual TimeSync::Clock::time_point SampleTime(TimeSync::Clock::time_point earliest = {})
  {
    if (earliest != TimeSync::Clock::time_point{})
      std::this_thread::sleep_until(earliest);
    return TimeSync::Clock::now();
  }
  virtual void Resimulate(bool active) = 0;
  virtual bool Late() = 0;
  virtual void Adjust(Pace pace) = 0;
  virtual void Apply(int frame, const AppliedPads& pads) = 0;
  // After a start-of-match hard sync's hold: the schedule restarts from now (her ResetThrottleToNow).
  virtual void ResetThrottle() {}
};

enum class Step
{
  Run,
  Resimulate,
  Wait,
  Ended,
  Error
};

class Scheduler
{
public:
  Scheduler(IMachine& machine, Transport& transport, const GameStart& game,
            int local_slot, PadRules rules);
  // CPU thread, at LOOP_TOP after GPU flush. Wait retries here without executing guest code.
  Step Update(TimeSync::Clock::time_point now);
  bool StartSuggestions(Suggest::Sender::Read read);
  void SetPadContext(const Suggest::PadContext& context);
  void PeerLeft(int port);
  void ReceiveSuggestion(int port, const Wire::Suggestion& suggestion);
  void ReceiveInputs(int port, int first, std::span<const Pad> pads);
  void ReceiveAck(int port, int frame, std::int8_t advantage);
  void ReceiveHealth(int port, Health health);

  int Current() const { return m_current; }
  // The pass that just started is a re-run and the next pass re-runs too: its picture is never shown.
  bool RerunFollows() const { return m_replaying && m_cursor < m_current; }
  int InputHorizon() const { return m_current + 32; }
  int Confirmed() const;
  const std::optional<Outcome>& Result() const { return m_outcome; }
  int Delay() const { return m_delay; }
  SchedulerStats Stats() const;
  // Why the transport ended the game, if it did (Transport::EndReason).
  const std::string& EndReason() const { return m_transport.EndReason(); }
  // Her PacedSleepLead: in the throttle's sleep before the next first run, take the inputs that
  // came in and return the frames a rollback would re-run (0: none), so the sleep can end early
  // and the re-run use the frame's spare time. Never while Update runs.
  int RollbackFramesPending(TimeSync::Clock::time_point now);
  // The measured cost of a rollback per re-run frame (load included), ms: her burst_ms_per_frame.
  double BurstMsPerFrame() const { return m_burst_ms_per_frame; }
  static std::int8_t Advantage(int current, int acked, int delay);
  static bool AtStart(std::uint32_t guest_counter) { return guest_counter == START_GAME_FRAME - 1; }

private:
  bool Remote(int port) const;
  void Complete();
  bool Send(bool early_rollback = false);
  bool CheckHealth(int frame);
  Step Finish(bool left, bool desync);
  void PrepareRecovery();
  Step Run();
  Step UpdateInner(TimeSync::Clock::time_point now);

  // Keep the end state alongside each start-of-frame save. An incorrect prediction
  // can create or erase both a quit and the transition into sudden death.
  struct EndState
  {
    int set_frame = -1;
    int winner = -1;
    bool quit = false;
    LedgeGrabs ledge{};
    int sudden_death = 0;
    int transition = -1;
    int local_quit_frame = -1;
  };
  struct Frame
  {
    Pads inputs{};
    EndState result;
  };
  struct PeerState
  {
    std::optional<Suggest::Receiver> suggestions;
    int received = -1;
    int acked = -1;
    std::int8_t advantage = 0;
  };
  struct HealthSlot
  {
    int frame = -1;
    Checksum local;
    bool sampled = false;
    std::uint32_t remaining = 0;
    std::array<std::optional<std::uint32_t>, 4> remote{};
    std::array<bool, 4> compared{};
  };
  IMachine& m_machine;
  Transport& m_transport;
  Control& m_control;
  int m_local;
  int m_delay;
  PadRules m_rules;
  TimeSync m_sync;
  double m_speed = 1;
  Omc::PadSampler m_sampler;
  std::optional<Suggest::Sender> m_sender;
  std::array<PeerState, 4> m_peers{};
  // The wire queue owns redundancy. Here we need only 7 prior frames, the most
  // recent repeated input and the bounded lookahead of a peer with delay 9.
  std::array<Frame, 64> m_frames{};
  std::array<HealthSlot, RECOVERY_WINDOW + 2 * PREDICTION_WINDOW + 2> m_health{};
  int m_current = 0;  // next first run
  int m_cursor = 0;   // next pass, possibly a re-run
  int m_wrong = -1;
  int m_pushed = -1;
  std::optional<TimeSync::Clock::time_point> m_sample_due;
  bool m_sync_pending = false;
  int m_health_through = -1;
  int m_first_pending_health = INT_MAX;
  int m_mismatch = -1;
  bool m_completed = false;
  bool m_replaying = false;
  std::optional<Outcome> m_outcome;
  bool m_valid = false;
  bool m_advanced = false;
  bool m_after_rollback = false;
  std::uint32_t m_guest_frame = START_GAME_FRAME - 1;
  SchedulerStats m_stats;
  bool m_waited = false;
  bool m_in_update = false;
  // Her BURST_MS_PER_FRAME_START and BURST_AVERAGE_WEIGHT.
  double m_burst_ms_per_frame = 5.0;
  std::optional<TimeSync::Clock::time_point> m_burst_start;
  int m_burst_frames = 0;
  // When the last first run started, for the late count (her LATE_MS, 2 ms).
  static constexpr std::int64_t LATE_US = 2000;
  std::optional<TimeSync::Clock::time_point> m_last_first_run;
  // The game's first update, and the newest time a poll ran (Update or RollbackFramesPending).
  std::optional<TimeSync::Clock::time_point> m_started;
  // Her HardTimeSync (Slippi's shouldSkipOnlineFrame): in the first HARD_SYNC_UNTIL frames, every
  // HARD_SYNC_INTERVAL, a side more than SYNC_T1_US ahead holds for the frames it is ahead, rounded
  // up, at most HARD_SYNC_MAX_FRAMES, still polling.
  static constexpr int HARD_SYNC_UNTIL = 120;
  static constexpr int HARD_SYNC_INTERVAL = 30;
  static constexpr int HARD_SYNC_MAX_FRAMES = 5;
  static constexpr double SYNC_T1_US = 10000;
  int m_last_hard_sync = -1;
  std::optional<TimeSync::Clock::time_point> m_hard_sync_start, m_hard_sync_until;
  TimeSync::Clock::time_point m_now{};
  double SinceStartMs() const;
};
}  // namespace Orca::BoProto
