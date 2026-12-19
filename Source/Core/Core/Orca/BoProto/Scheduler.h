// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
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
// may run off this thread, with fixed endpoints for the connection lifetime.
class Transport
{
public:
  using SendPacket = std::function<bool(int, const Wire::Bytes&)>;
  using NextPacket = std::function<std::optional<Mm::Client::Packet>()>;
  Transport(Control& control, const MatchFound& match, Mm::Client& client);
  Transport(Control& control, const MatchFound& match, SendPacket send, NextPacket receive);

  ~Transport();

  // Poll even at barriers. BeginGame at BarrierPassed, AtStart(Synced()) at 119.
  bool Poll(TimeSync::Clock::time_point now, Scheduler* scheduler = nullptr);
  void BeginGame();
  void EndGame();
  // Final local exit, including shutdown after cancellation. Keep the socket
  // alive through the last disconnect retry in the transport destructor.
  void Leave(std::string_view reason = {});
  std::optional<int> PeerDesync() const { return m_peer_desync; }
  bool HeardPeer() const { return m_heard; }
  bool RemoteReady() const { return m_remote_ready; }
  void Cancel() { m_cancelled = true; }
  bool Synced() const;
  std::vector<ControlEvent> TakeEvents();
  void SendControl();
  bool Push(int frame, const Pad& input);
  void ConfigureSender(Suggest::Sender& sender) const;
  void SendSuggestion(int port, const Wire::SuggestionBytes& packet);
  bool Flush(int port, std::int8_t advantage, std::optional<Health> health);
  LinkTiming Timing() const;
  Control& Session() { return m_control; }

private:
  struct Link
  {
    Peer peer;
    bool suggestions = false;
    std::optional<Wire::Sync> sync;
    std::optional<Wire::Queue> queue;
    std::optional<std::uint64_t> last_input_ms;
    std::deque<double> rtt;
    double ping = 0;
    double jitter = 0;
  };
  void Send(int slot, const Wire::Bytes& bytes);
  bool Receive(const Mm::Client::Packet& packet, Scheduler* scheduler);
  void RecordRtt(Link& link, double ms);
  void ReceiveControl(int slot, const std::string& text);
  Control& m_control;
  std::mutex m_send_lock;
  SendPacket m_send;
  std::uint64_t m_lost_sends = 0;
  TimeSync::Clock::time_point m_next_loss_log{};
  NextPacket m_receive;
  Mm::Client* m_client = nullptr;
  std::array<std::optional<Link>, 4> m_links;
  std::uint16_t m_magic = 0;
  std::uint64_t m_ms = 0;
  std::uint64_t m_next_ping = 0;
  std::optional<int> m_peer_desync;
  bool m_initial_health = false;
  bool m_heard = false;
  bool m_remote_ready = false;
  bool m_reports_behind = false;
  std::atomic<bool> m_cancelled = false;
  Wire::Reassembler m_fragments;
  std::uint32_t m_id = 0;
  std::size_t m_piece = 0;
  std::string m_last;
  std::vector<ControlEvent> m_events;
  std::thread m_disconnects;
};

struct Outcome
{
  GameEnd end;
  std::uint32_t guest_frame;
  int set_frame;
  bool quit;
  int mismatch;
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
};

struct IMachine
{
  virtual ~IMachine() = default;
  virtual bool Save(int frame) = 0;
  virtual bool Load(int frame) = 0;
  virtual Observation Observe() = 0;
  virtual Pad Sample() = 0;
  virtual void Resimulate(bool active) = 0;
  virtual bool Late() = 0;
  virtual void Adjust(Pace pace) = 0;
  virtual void Apply(int frame, const AppliedPads& pads) = 0;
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
  void ReceiveSuggestion(int port, const Wire::Suggestion& suggestion);
  void ReceiveInputs(int port, int first, std::span<const Pad> pads);
  void ReceiveAck(int port, int frame, std::int8_t advantage);
  void ReceiveHealth(int port, Health health);

  int Current() const { return m_current; }
  int InputHorizon() const { return m_current + 32; }
  int Confirmed() const;
  const std::optional<Outcome>& Result() const { return m_outcome; }
  int Delay() const { return m_delay; }
  static std::int8_t Advantage(int current, int acked, int delay);
  static bool AtStart(std::uint32_t guest_counter) { return guest_counter == START_GAME_FRAME - 1; }

private:
  bool Remote(int port) const;
  void Complete();
  bool Send();
  bool CheckHealth(int frame);
  Step Finish(bool left, bool desync);
  Step Run();

  // Keep the end state alongside each start-of-frame save. An incorrect prediction
  // can create or erase both a quit and the transition into sudden death.
  struct EndState
  {
    int set_frame = -1;
    int winner = -1;
    bool quit = false;
    int sudden_death = 0;
    int transition = -1;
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
    std::array<std::optional<std::uint32_t>, 4> remote{};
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
  std::array<HealthSlot, 128> m_health{};
  int m_current = 0;  // next first run
  int m_cursor = 0;   // next pass, possibly a re-run
  int m_wrong = -1;
  int m_pushed = -1;
  int m_sent_health = -1;
  int m_mismatch = -1;
  bool m_completed = false;
  bool m_replaying = false;
  std::optional<Outcome> m_outcome;
  bool m_valid = false;
  bool m_advanced = false;
  bool m_after_rollback = false;
  std::uint32_t m_guest_frame = START_GAME_FRAME - 1;
};
}  // namespace Orca::BoProto
