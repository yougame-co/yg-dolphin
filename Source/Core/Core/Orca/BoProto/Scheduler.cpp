// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Scheduler.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <utility>

#include <picojson.h>

#include "BrawlOnline/Online/Timeouts.h"

namespace Orca::BoProto
{
Transport::Transport(Control& control, const MatchFound& match, Mm::Client& client)
    : Transport(control, match, [&client](int slot, const Wire::Bytes& packet) {
        return client.Send(slot, packet);
      }, [&client] { return client.Receive(); })
{
  m_client = &client;
}

Transport::Transport(Control& control, const MatchFound& match, SendPacket send, NextPacket receive)
    : m_control(control), m_send(std::move(send)), m_receive(std::move(receive))
{
  for (const auto& peer : match.peers)
    if (peer.slot >= 0 && peer.slot < 4 && peer.slot != match.local_slot)
      m_links[peer.slot].emplace().peer = peer;
}

Transport::~Transport()
{
  if (m_disconnects.joinable())
    m_disconnects.join();
}

void Transport::Send(int slot, const Wire::Bytes& bytes)
{
  // Both ENet adapters report short or would-block writes as false. UDP loss
  // is recoverable. Only the peer's progress and session state decide liveness.
  std::lock_guard lock(m_send_lock);
  if (m_send(slot, bytes))
    return;
  ++m_lost_sends;
  const auto now = TimeSync::Clock::now();
  if (m_lost_sends == 1 || now >= m_next_loss_log)
  {
    std::fprintf(stderr, "BO UDP send failures: %llu total\n",
                 static_cast<unsigned long long>(m_lost_sends));
    m_next_loss_log = now + std::chrono::seconds(5);
  }
}

void Transport::BeginGame()
{
  m_peer_desync.reset();
  m_magic = Wire::NewMagic();
  m_initial_health = true;
  for (auto& link : m_links)
  {
    if (!link)
      continue;
    link->sync.emplace(m_magic);
    link->queue.reset();
    link->rtt.clear();
    link->ping = link->jitter = 0;
    link->last_input_ms.reset();
  }
}

void Transport::EndGame()
{
  m_magic = 0;
  m_initial_health = false;
  m_remote_ready = false;
  for (auto& link : m_links)
  {
    if (!link)
      continue;
    link->sync.reset();
    link->queue.reset();
  }
}

void Transport::Leave(std::string_view reason)
{
  Cancel();
  m_control.Leave(reason);
  SendControl();

  // Control closes immediately. GekkoNet also repeats Disconnect for each
  // completed handshake. Snapshot the destination magics before EndGame.
  std::vector<Mm::Client::Packet> packets;
  for (int slot = 0; slot < 4; ++slot)
  {
    const auto& link = m_links[slot];
    if (link && link->queue)
    {
      const Wire::Message disconnect{link->sync->RemoteMagic(), Wire::Disconnect{}};
      packets.push_back({slot, Wire::Encode(Wire::Gameplay{{disconnect}})});
    }
  }
  EndGame();
  if (packets.empty())
    return;

  for (const auto& packet : packets)
    Send(packet.slot, packet.bytes);
  // Return to the menu without sleeping on the CPU thread. Only final
  // teardown waits for any sends still outstanding before closing the socket.
  m_disconnects = std::thread([this, packets = std::move(packets)] {
    for (int retry = 1; retry < 5; ++retry)
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      for (const auto& packet : packets)
        Send(packet.slot, packet.bytes);
    }
  });
}

bool Transport::Synced() const
{
  return m_magic && std::ranges::all_of(m_links, [](const auto& link) {
    return !link || link->queue.has_value();
  });
}

void Transport::RecordRtt(Link& link, double ms)
{
  if (ms < 0 || ms > 10000)
    return;
  // GekkoNet NetStats takes the last ten in-game echoes. Jitter is the
  // mean absolute difference of adjacent samples, not a deviation from RTT.
  auto& rtt = link.rtt;
  rtt.push_back(ms);
  if (rtt.size() > 10)
    rtt.pop_front();
  double total = 0, delta = 0;
  for (size_t i = 0; i < rtt.size(); ++i)
  {
    total += rtt[i];
    if (i)
      delta += std::abs(rtt[i] - rtt[i - 1]);
  }
  link.ping = total / rtt.size();
  link.jitter = rtt.size() > 1 ? delta / (rtt.size() - 1) : 0;
}

LinkTiming Transport::Timing() const
{
  LinkTiming result;
  for (const auto& link : m_links)
  {
    if (link && link->ping + link->jitter > result.ping_ms + result.jitter_ms)
    {
      result.ping_ms = link->ping;
      result.jitter_ms = link->jitter;
    }
  }
  if (m_reports_behind)
    result.behind = m_control.Remote().behind;
  return result;
}

void Transport::ReceiveControl(int slot, const std::string& text)
{
  if (!m_control.Receive(slot, text))
    return;
  // Control owns protocol validation. The menu also needs the peer's lock bit
  // before the stage is chosen, and pacing distinguishes an absent behind bit.
  picojson::value state;
  if (!picojson::parse(state, text).empty() || !state.is<picojson::object>() ||
      state.get("t") != picojson::value("st"))
    return;
  m_links[slot]->suggestions = m_control.Remote().suggestions;
  m_heard = true;
  m_reports_behind = state.get("behind").is<bool>();
  const auto& lock = state.get("lock");
  m_remote_ready = lock.is<picojson::object>() && lock.get("ready") == picojson::value(true) &&
                   lock.get("game") == picojson::value(double(m_control.CurrentGame().match_index) + 1);
}

bool Transport::Receive(const Mm::Client::Packet& packet, Scheduler* scheduler)
{
  const int slot = packet.slot;
  if (slot < 0 || slot >= 4 || !m_links[slot])
    return true;
  auto& link = *m_links[slot];
  const auto datagram = Wire::Decode(packet.bytes);
  if (!datagram)
    return true;
  if (const auto* ping = std::get_if<Wire::Ping>(&*datagram))
  {
    if (!ping->pong)
    {
      Send(slot, Wire::Encode(Wire::Ping{ping->stamp_us, true}));
      return true;
    }
    if (m_ms >= ping->stamp_us / 1000)
      m_control.SetRtt(static_cast<double>(m_ms - ping->stamp_us / 1000));
  }
  if (const auto* control = std::get_if<Wire::Control>(&*datagram))
    ReceiveControl(slot, control->json);
  if (const auto* piece = std::get_if<Wire::Fragment>(&*datagram))
    if (auto text = m_fragments.Add(slot, *piece))
      ReceiveControl(slot, *text);
  if (const auto* suggestion = std::get_if<Wire::Suggestion>(&*datagram))
  {
    if (scheduler && link.queue && !m_cancelled && m_control.SuggestionsEnabled())
      scheduler->ReceiveSuggestion(slot, *suggestion);
    return true;
  }
  const auto* game = std::get_if<Wire::Gameplay>(&*datagram);
  if (!game || !link.sync)
    return true;
  for (const auto& message : game->messages)
  {
    if (const auto reply = link.sync->Receive(message, m_ms))
      Send(slot, Wire::Encode(Wire::Gameplay{{*reply}}));
  }
  if (!link.queue && link.sync->Synced())
    link.queue.emplace(m_magic, link.sync->RemoteMagic());
  if (!link.queue)
    return true;
  for (const auto& body : link.queue->Receive(*game))
  {
    if (std::holds_alternative<Wire::Disconnect>(body))
      return false;
    if (const auto* echo = std::get_if<Wire::NetworkHealth>(&body);
        echo && echo->received && echo->send_time <= m_ms)
      RecordRtt(link, static_cast<double>(m_ms - echo->send_time));
    if (!scheduler)
      continue;
    if (const auto* ack = std::get_if<Wire::InputAck>(&body))
      scheduler->ReceiveAck(slot, ack->ack_frame, ack->frame_advantage);
    if (const auto* health = std::get_if<Health>(&body))
      scheduler->ReceiveHealth(slot, *health);
  }
  return true;
}

bool Transport::Poll(TimeSync::Clock::time_point now, Scheduler* scheduler)
{
  if (m_cancelled)
    return false;
  using namespace std::chrono;
  const auto us = duration_cast<microseconds>(now.time_since_epoch());
  m_ms = duration_cast<milliseconds>(us).count();
  if (m_client)
    m_client->PumpOnline();
  // Stock sends a standalone health probe before sync establishes a destination magic.
  if (m_initial_health)
  {
    const auto probe = Wire::Encode(Wire::Gameplay{{{0, Wire::NetworkHealth{m_ms, false}}}});
    for (int slot = 0; slot < 4; ++slot)
      if (m_links[slot])
        Send(slot, probe);
    m_initial_health = false;
  }
  for (int count = 0; count < 256; ++count)
  {
    const auto packet = m_receive();
    if (!packet)
      break;
    if (!Receive(*packet, scheduler))
      return false;
  }
  for (int slot = 0; slot < 4; ++slot)
  {
    auto& link = m_links[slot];
    if (!link)
      continue;
    if (m_ms >= m_next_ping)
      Send(slot, Wire::Encode(Wire::Ping{static_cast<std::uint64_t>(us.count())}));
    if (!link->sync)
      continue;
    if (const auto msg = link->sync->Poll(m_ms))
      Send(slot, Wire::Encode(Wire::Gameplay{{*msg}}));
    if (!link->queue && link->sync->Synced())
      link->queue.emplace(m_magic, link->sync->RemoteMagic());
    if (scheduler && link->queue)
    {
      const auto inputs = link->queue->Drain(scheduler->InputHorizon());
      scheduler->ReceiveInputs(slot, inputs.start_frame, inputs.pads);
      // Start at the first running poll, after the barrier. Health, acks and
      // duplicates cannot keep a stalled game alive without new contiguous inputs.
      if (!link->last_input_ms || !inputs.pads.empty())
        link->last_input_ms = m_ms;
      if (m_ms - *link->last_input_ms >= Online::PeerSilenceTimeoutMs(scheduler->Delay()))
        return false;
    }
  }
  if (m_ms >= m_next_ping)
    m_next_ping = m_ms + (scheduler ? 1000 : 200);
  m_control.Tick(us);
  bool active = true;
  for (auto& event : m_control.TakeEvents())
  {
    using Kind = ControlEvent::Kind;
    if (event.kind == Kind::Desync)
      m_peer_desync = event.end.end_frame;
    if (event.kind == Kind::PeerLeft || event.kind == Kind::Desync ||
        event.kind == Kind::Timeout || event.kind == Kind::SetupMismatch)
      active = false;
    m_events.push_back(std::move(event));
  }
  SendControl();
  return active;
}

std::vector<ControlEvent> Transport::TakeEvents()
{
  return std::exchange(m_events, {});
}

void Transport::SendControl()
{
  for (const auto& json : m_control.TakeMessages())
  {
    if (m_last != json)
    {
      m_last = json;
      ++m_id;
      m_piece = 0;
    }
    for (const auto& packet : Wire::EncodeControl(json, m_id, m_control.Remote().small_pieces,
                                                   m_piece++))
      for (int slot = 0; slot < 4; ++slot)
        if (m_links[slot])
          Send(slot, packet);
  }
}

void Transport::ConfigureSender(Suggest::Sender& sender) const
{
  for (const auto& link : m_links)
    if (link)
      sender.SetPeer(link->peer, link->suggestions, link->queue.has_value(), m_cancelled);
}

void Transport::SendSuggestion(int port, const Wire::SuggestionBytes& packet)
{
  // Send immediately on the punched socket. Loss is harmless and never
  // disconnects the game. Only the atomic cancellation flag crosses threads.
  if (!m_cancelled)
    Send(port, Wire::Bytes(packet.begin(), packet.end()));
}

bool Transport::Push(int frame, const Pad& input)
{
  for (auto& link : m_links)
    if (link && (!link->queue || !link->queue->Push(frame, input)))
      return false;
  return true;
}

bool Transport::Flush(int port, std::int8_t advantage, std::optional<Health> health)
{
  if (port < 0 || port >= 4 || !m_links[port] || !m_links[port]->queue)
    return false;
  auto& queue = *m_links[port]->queue;
  for (const auto& packet : queue.Flush(m_ms, advantage, m_control.Remote().bundles, health))
    Send(port, packet);
  return true;
}

PadRules RulesForGame(const Control& control, std::uint8_t ports)
{
  return {ports, control.Holds(), control.LastCountdown(), static_cast<int>(control.HoldsUntil())};
}

Scheduler::Scheduler(IMachine& machine, Transport& transport,
                     const GameStart& game, int local_slot, PadRules rules)
    : m_machine(machine), m_transport(transport), m_control(transport.Session()), m_local(local_slot),
      m_delay(std::clamp(game.input_delay, 0, 9)), m_rules(rules)
{
  m_valid = local_slot >= 0 && local_slot < 4 && (rules.ports & (1 << local_slot)) &&
            rules.ports <= 15 && std::popcount(rules.ports) >= 2;
  if (m_control.SuggestionsEnabled())
    for (int port = 0; port < 4; ++port)
      if (Remote(port))
        m_peers[port].suggestions.emplace(std::popcount(rules.ports) >= 3);
}

bool Scheduler::StartSuggestions(Suggest::Sender::Read read)
{
  if (!m_valid || !m_control.SuggestionsEnabled() || m_sender)
    return false;
  auto& sender = m_sender.emplace([&transport = m_transport](int slot, const auto& bytes) {
    transport.SendSuggestion(slot, bytes);
  });
  m_transport.ConfigureSender(sender);
  if (sender.Start(m_sampler, std::move(read)))
    return true;
  m_sender.reset();
  return false;
}

void Scheduler::SetPadContext(const Suggest::PadContext& context)
{
  if (m_sender)
    m_sender->SetContext(context);
}

void Scheduler::ReceiveSuggestion(int port, const Wire::Suggestion& suggestion)
{
  if (Remote(port) && m_peers[port].suggestions)
    m_peers[port].suggestions->Receive(suggestion);
}

bool Scheduler::Remote(int port) const
{
  return port >= 0 && port < 4 && port != m_local && (m_rules.ports & (1 << port));
}

int Scheduler::Confirmed() const
{
  int frame = m_pushed;
  for (int port = 0; port < 4; ++port)
    if (Remote(port))
      frame = std::min(frame, m_peers[port].received);
  return frame;
}

std::int8_t Scheduler::Advantage(int current, int acked, int delay)
{
  return static_cast<std::int8_t>(std::clamp(std::int64_t{current} - acked + delay,
                                             std::int64_t{-128}, std::int64_t{127}));
}

void Scheduler::ReceiveInputs(int port, int first, std::span<const Pad> pads)
{
  if (!Remote(port) || first < 0)
    return;
  auto& peer = m_peers[port];
  for (const Pad& pad : pads)
  {
    if (first > peer.received + 1 || first > InputHorizon())
      return;
    if (first == peer.received + 1)
    {
      auto& input = m_frames[first % m_frames.size()].inputs[port];
      if (peer.suggestions)
        peer.suggestions->NoteRemoteInput(first, pad, first < m_current ? &input : nullptr);
      if (first < m_current && input != pad && (m_wrong < 0 || first < m_wrong))
        m_wrong = first;
      input = pad;
      peer.received = first;
    }
    ++first;
  }
}

void Scheduler::ReceiveAck(int port, int frame, std::int8_t advantage)
{
  if (Remote(port) && frame > m_peers[port].acked && frame <= m_pushed)
  {
    m_peers[port].acked = frame;
    m_peers[port].advantage = advantage;
  }
}

void Scheduler::ReceiveHealth(int port, Health health)
{
  if (!Remote(port) || health.frame < 0 || health.frame < m_sent_health - 100 ||
      health.frame > m_current + PREDICTION_WINDOW)
    return;
  auto& slot = m_health[health.frame % m_health.size()];
  if (slot.frame != health.frame)
  {
    slot = {};
    slot.frame = health.frame;
  }
  slot.remote[port] = health.checksum;
  if (health.frame <= m_sent_health)
    CheckHealth(health.frame);
}

bool Scheduler::CheckHealth(int frame)
{
  const auto& slot = m_health[frame % m_health.size()];
  for (auto crc : slot.remote)
  {
    if (crc && *crc != slot.local.crc)
    {
      m_mismatch = frame;
      return false;
    }
  }
  return true;
}

void Scheduler::Complete()
{
  const int frame = m_cursor - 1;
  const Observation obs = m_machine.Observe();
  m_guest_frame = obs.checksum.game_frame;
  auto& slot = m_health[frame % m_health.size()];
  if (slot.frame != frame)
  {
    slot = {};
    slot.frame = frame;
  }
  slot.local = obs.checksum;

  auto result = m_frames[frame % m_frames.size()].result;
  bool set = obs.game_set;
  if (result.sudden_death < 2)
  {
    const bool transition = result.sudden_death == 0 ? set && obs.tie : !obs.scene_set;
    set = result.sudden_death == 0 && set && !obs.tie;
    if (!transition)
      result.transition = -1;
    else if (result.transition < 0)
      result.transition = frame;
    else if (m_cursor >= result.transition + END_TAIL_FRAMES)
    {
      ++result.sudden_death;
      result.transition = -1;
    }
  }
  else
  {
    set = set && obs.scene_set;
  }
  if (result.set_frame < 0 && (set || obs.quit))
  {
    result.set_frame = frame;
    result.quit = !set;
    result.winner = obs.winner;
  }
  m_frames[m_cursor % m_frames.size()].result = result;
  m_completed = false;
}

Step Scheduler::Finish(bool left, bool desync)
{
  m_sender.reset();
  const auto& result = m_frames[m_cursor % m_frames.size()].result;
  m_outcome = Outcome{{m_current, desync || left ? -1 : result.winner, desync, left},
                      m_guest_frame, result.set_frame, result.quit, m_mismatch};
  if (desync)
  {
    const auto& local = m_health[m_mismatch % m_health.size()].local;
    DesyncParts parts;
    parts.rng = local.rng;
    parts.fighters = local.fighters;
    parts.fighters_crc = local.fighters_crc;
    m_control.Desync(m_mismatch, &parts);
  }
  else if (!left)
  {
    // Only now is the set irrevocable. Control computes the same tail and
    // emits the end event immediately when advanced to this frame.
    if (result.quit)
      m_control.Quit(result.set_frame);
    else
      m_control.GameSet(result.set_frame, result.winner);
    m_control.Advance(m_current);
  }
  m_transport.SendControl();
  m_transport.EndGame();
  return Step::Ended;
}

bool Scheduler::Send()
{
  if (m_sender)
    m_transport.ConfigureSender(*m_sender);
  const int target = m_current + m_delay;
  const bool fresh = m_pushed < target;
  const int first = m_pushed + 1;
  if (fresh)
  {
    // The first poll queues the entire zero prefix and the sample together.
    while (m_pushed < target)
    {
      ++m_pushed;
      auto& input = m_frames[m_pushed % m_frames.size()].inputs[m_local];
      input = m_pushed < m_delay ? Pad{} : LocalInput(m_machine.Sample());
      const auto read_us = std::chrono::duration_cast<std::chrono::microseconds>(
                               TimeSync::Clock::now().time_since_epoch()).count();
      if (!m_transport.Push(m_pushed, input))
        return false;
      if (m_sender && m_pushed >= m_delay)
        m_sender->NoteLocalInput(m_pushed, read_us, input, m_speed);
    }
  }
  std::optional<Health> health;
  const int safe = m_current - PREDICTION_WINDOW - 1;
  if (safe > m_sent_health)
  {
    m_sent_health = safe;
    health = Health{safe, m_health[safe % m_health.size()].local.crc};
    CheckHealth(safe);
  }
  for (int port = 0; port < 4; ++port)
  {
    if (!Remote(port))
      continue;
    const auto& peer = m_peers[port];
    const auto advantage = Advantage(m_current, peer.received, m_delay);
    if (fresh)
      m_sync.Sample(port, first, advantage, peer.advantage);
    if (!m_transport.Flush(port, advantage, health))
      return false;
  }
  return true;
}

Step Scheduler::Run()
{
  auto& inputs = m_frames[m_cursor % m_frames.size()].inputs;
  for (int port = 0; port < 4; ++port)
  {
    auto& peer = m_peers[port];
    if (!Remote(port) || m_cursor <= peer.received)
      continue;
    const Pad last = peer.received < 0 ? Pad{} :
                                         m_frames[peer.received % m_frames.size()].inputs[port];
    inputs[port] = peer.suggestions ?
                       peer.suggestions->PredictionFor(m_cursor, !m_replaying).value_or(last) :
                       last;
  }
  m_machine.Apply(m_cursor, NormalizePads(inputs, m_rules, m_cursor));
  m_completed = true;
  ++m_cursor;
  if (m_replaying)
    return Step::Resimulate;
  m_current = m_cursor;
  return Step::Run;
}

Step Scheduler::Update(TimeSync::Clock::time_point now)
{
  if (m_outcome)
    return Step::Ended;
  if (!m_valid)
    return Step::Error;
  // Save tag N is the start of N. The checksum of that same state belongs to N-1.
  if (!m_machine.Save(m_cursor))
    return Step::Error;
  if (m_completed)
    Complete();
  if (m_cursor < m_current)
    return Run();
  if (m_replaying)
  {
    m_machine.Resimulate(false);
    m_replaying = false;
    m_after_rollback = true;
  }
  const auto& result = m_frames[m_cursor % m_frames.size()].result;
  if (result.set_frame >= 0 && m_current >= result.set_frame + END_TAIL_FRAMES)
    return Finish(false, false);
  if (!m_transport.Poll(now, this) || !Send())
  {
    if (const auto frame = m_transport.PeerDesync())
    {
      m_sender.reset();
      // Control already answered the peer and advanced to the next game.
      m_outcome = Outcome{{m_current, -1, true, false}, m_guest_frame, result.set_frame,
                           result.quit, *frame};
      m_transport.EndGame();
      return Step::Ended;
    }
    return Finish(true, false);
  }
  if (m_mismatch >= 0)
    return Finish(false, true);
  if (m_wrong >= 0)
  {
    if (m_current - m_wrong > PREDICTION_WINDOW || !m_machine.Load(m_wrong))
      return Step::Error;
    m_cursor = m_wrong;
    m_wrong = -1;
    m_replaying = true;
    m_machine.Resimulate(true);
    return Run();
  }
  if (m_current - Confirmed() > PREDICTION_WINDOW)
    return Step::Wait;
  const bool late = m_machine.Late() && !m_after_rollback && !m_advanced;
  const auto link = m_transport.Timing();
  const Pace pace = m_sync.Update(m_current, now, m_delay, link, late);
  m_advanced = pace.advance;
  m_after_rollback = false;
  m_speed = pace.speed;
  m_machine.Adjust(pace);
  if (m_current % 30 == 0)
    m_control.SetPerformance(pace.behind, 0);
  return Run();
}
}  // namespace Orca::BoProto
