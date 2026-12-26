// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BoProto/Scheduler.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <utility>

#include <fmt/format.h>
#include <picojson.h>

#include "BrawlOnline/Online/Timeouts.h"

namespace Orca::BoProto
{
namespace
{
constexpr std::uint64_t CLAIM_HOLD_MS = 2000;
constexpr std::uint64_t CLAIM_TIMEOUT_MS = 5000;
constexpr std::uint64_t RETRY_MS = 200;
constexpr int INPUT_HISTORY = 128;
}  // namespace

Transport::Transport(Control& control, const MatchFound& match, Mm::Client& client)
    : Transport(control, match, [&client](int slot, const Wire::Bytes& packet) {
        return client.Send(slot, packet);
      }, [&client] { return client.Receive(); }, &client.RouteCheck())
{
  m_client = &client;
}

Transport::Transport(Control& control, const MatchFound& match, SendPacket send, NextPacket receive,
                     Mm::Rebind* rebind)
    : m_control(control), m_send(std::move(send)), m_receive(std::move(receive)), m_rebind(rebind)
{
  for (const auto& peer : match.peers)
    if (peer.slot >= 0 && peer.slot < 4 && peer.slot != match.local_slot)
      m_links[peer.slot].emplace().peer = peer;
  // Preserve the original policy even after only two players remain.
  m_use_claims = UsesDepartureClaims(control.Ports());
  // Gekko handles count occupied ports in order, including the local one.
  int handle = 0;
  for (int slot = 0; slot < 4; ++slot)
  {
    if (m_links[slot])
      m_links[slot]->handle = handle++;
    else if (slot == match.local_slot)
      ++handle;
  }
}

Transport::~Transport()
{
  if (m_rebind)
    *m_rebind = {};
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
    std::fprintf(stderr, "BO UDP send failure to P%d (%llu total)\n", slot + 1,
                 static_cast<unsigned long long>(m_lost_sends));
    m_next_loss_log = now + std::chrono::seconds(5);
  }
}

void Transport::BeginGame(std::uint16_t magic)
{
  if (m_rebind)
  {
    std::uint8_t remotes = 0;
    for (int slot = 0; slot < 4; ++slot)
      if (m_links[slot])
        remotes |= 1u << slot;
    m_rebind->Begin(remotes);
  }
  m_peer_desync.reset();
  m_magic = magic;
  m_initial_health = true;
  m_sleep_poll = false;
  m_last_game_poll_ms.reset();
  for (auto& link : m_links)
  {
    if (!link)
      continue;
    link->sync.emplace(m_magic);
    link->queue.reset();
    link->rtt.clear();
    link->ping = link->jitter = 0;
    link->last_input_ms.reset();
    link->pause_granted = false;
    link->history.clear();
    link->last = link->supplied = -1;
    link->departure.reset();
  }
}

void Transport::EndGame()
{
  if (m_rebind)
    *m_rebind = {};
  m_magic = 0;
  m_initial_health = false;
  for (auto& link : m_links)
  {
    if (!link)
      continue;
    link->ready = false;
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
    if (link && !link->departure && link->queue)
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

bool Transport::HeardPeer() const
{
  return std::ranges::all_of(m_links, [](const auto& link) {
    return !link || link->departure || link->heard;
  });
}

std::uint8_t Transport::Unheard() const
{
  std::uint8_t mask = 0;
  for (int port = 0; port < 4; ++port)
    if (m_links[port] && !m_links[port]->heard)
      mask |= static_cast<std::uint8_t>(1u << port);
  return mask;
}

bool Transport::RemoteReady() const
{
  return std::ranges::all_of(m_links, [](const auto& link) {
    return !link || link->departure || link->ready;
  });
}

LinkTiming Transport::Timing() const
{
  LinkTiming result;
  result.sleep_poll = m_sleep_poll;
  for (const auto& link : m_links)
  {
    if (!link || link->departure)
      continue;
    // Stock WorstLink chooses the highest average ping, then takes jitter
    // from that same link. A jitter spike elsewhere must not win the draw.
    if (link->ping > result.ping_ms)
    {
      result.ping_ms = link->ping;
      result.jitter_ms = link->jitter;
    }
    const auto& status = m_control.Remote(link->peer.slot);
    // Stock PeerBehind treats a link with no report yet as behind.
    result.behind = result.behind.value_or(false) || !status.reports_behind || status.behind;
  }
  return result;
}

void Transport::ReceiveControl(int slot, const std::string& text)
{
  if (!m_control.Receive(slot, text))
    return;
  m_links[slot]->last_packet_ms = m_ms;
  picojson::value state;
  if (!picojson::parse(state, text).empty() || state.get("t") != picojson::value("st"))
    return;
  auto& link = *m_links[slot];
  link.heard = true;
  link.ready = m_control.Remote(slot).ready;
}

bool Transport::Receive(const Mm::Client::Packet& packet, Scheduler* scheduler)
{
  const int slot = packet.slot;
  if (slot < 0 || slot >= 4 || !m_links[slot] || Departed(slot))
    return true;
  auto& link = *m_links[slot];
  const auto datagram = Wire::Decode(packet.bytes);
  if (!datagram)
    return true;
  // A known peer can lose most of a large barrier state for several seconds.
  // Its datagrams prove reachability, never initial contact or input progress.
  if (!scheduler && link.heard)
    link.last_packet_ms = m_ms;
  if (const auto* ping = std::get_if<Wire::Ping>(&*datagram))
  {
    if (!ping->pong)
    {
      Send(slot, Wire::Encode(Wire::Ping{ping->stamp_us, true}));
      return true;
    }
    if (m_ms >= ping->stamp_us / 1000)
    {
      link.control_rtt = static_cast<double>(m_ms - ping->stamp_us / 1000);
      m_control.SetRtt(slot, link.control_rtt);
    }
  }
  if (const auto* control = std::get_if<Wire::Control>(&*datagram))
    ReceiveControl(slot, control->json);
  if (const auto* piece = std::get_if<Wire::Fragment>(&*datagram))
    if (auto text = m_fragments.Add(slot, *piece))
      ReceiveControl(slot, *text);
  if (m_control.Remote(slot).left)
    return Drop(slot, scheduler);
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
    {
      link.last_packet_ms = m_ms;
      Send(slot, Wire::Encode(Wire::Gameplay{{*reply}}));
    }
    else if (message.magic == m_magic && m_magic)
      link.last_packet_ms = m_ms;
  }
  if (!link.queue && link.sync->Synced())
    link.queue.emplace(m_magic, link.sync->RemoteMagic());
  if (!link.queue)
    return true;
  for (const auto& body : link.queue->Receive(*game))
  {
    if (std::holds_alternative<Wire::Disconnect>(body))
      return Drop(slot, scheduler);
    if (const auto* echo = std::get_if<Wire::NetworkHealth>(&body);
        echo && echo->received && echo->send_time <= m_ms)
      RecordRtt(link, static_cast<double>(m_ms - echo->send_time));
    if (!scheduler)
      continue;
    if (const auto* claim = std::get_if<Wire::DisconnectClaim>(&body);
        m_use_claims && claim && !Claim(slot, *claim, *scheduler))
      return false;
    if (const auto* ack = std::get_if<Wire::InputAck>(&body))
      scheduler->ReceiveAck(slot, ack->ack_frame, ack->frame_advantage);
    if (const auto* health = std::get_if<Health>(&body))
      scheduler->ReceiveHealth(slot, *health);
  }
  if (m_rebind)
    m_rebind->Track(slot, *link.queue);
  return true;
}

bool Transport::Departed(int slot) const
{
  return slot >= 0 && slot < 4 && m_links[slot] && m_links[slot]->departure.has_value();
}

bool Transport::AnyDeparture() const
{
  return std::ranges::any_of(m_links, [](const auto& link) { return link && link->departure; });
}

void Transport::Remember(Link& link, std::span<const Pad> pads)
{
  for (const auto& pad : pads)
  {
    link.history.push_back(pad);
    if (link.history.size() > INPUT_HISTORY)
      link.history.pop_front();
    ++link.last;
  }
}

bool Transport::Drop(int slot, Scheduler* scheduler, bool timeout)
{
  if (!scheduler || !Synced())
  {
    m_end_reason = fmt::format("P{} left before game start", slot + 1);
    return false;
  }
  auto& link = *m_links[slot];
  if (!m_use_claims)
  {
    m_end_reason = timeout ? fmt::format("P{} silence timeout (no new input)", slot + 1) :
                             fmt::format("P{} sent Disconnect", slot + 1);
    return false;
  }
  // Include real inputs that arrived earlier in this very poll, even when
  // Disconnect shared their bundle. Keep the original roster and handles.
  DrainInputs(link, slot, *scheduler);
  Remember(link, link.queue->Drain().pads);
  auto& departure = link.departure.emplace();
  departure.raised_ms = m_ms;
  if (timeout)
    departure.retries = 5;
  m_control.MarkDeparted(slot);
  scheduler->PeerLeft(slot);
  if (std::ranges::none_of(m_links, [](const auto& peer) { return peer && !peer->departure; }))
  {
    m_end_reason = fmt::format("all remote peers left (last P{})", slot + 1);
    return false;
  }
  return true;
}

bool Transport::Claim(int source, const Wire::DisconnectClaim& claim, Scheduler& scheduler)
{
  for (int slot = 0; slot < 4; ++slot)
  {
    if (!m_links[slot] || m_links[slot]->handle != claim.player)
      continue;  // includes claims about the local actor
    auto& link = *m_links[slot];
    if (!link.departure && !Drop(slot, &scheduler))
      return false;
    auto& departure = *link.departure;
    const int last = claim.start_frame + static_cast<int>(claim.pads.size()) - 1;
    departure.claimed[source] = last;
    if (last <= link.last)
      return true;
    const int next = link.last + 1;
    if (m_ms - departure.raised_ms >= CLAIM_HOLD_MS || next < claim.start_frame ||
        scheduler.Current() - next > PREDICTION_WINDOW || last - link.supplied > INPUT_HISTORY)
    {
      m_end_reason = fmt::format("late or unbridgeable disconnect claim for P{}", slot + 1);
      return false;
    }
    Remember(link, std::span(claim.pads).subspan(next - claim.start_frame));
    departure.raised_ms = m_ms;
    departure.next_claim_ms = 0;
    return true;
  }
  return true;
}

std::optional<int> Transport::DisconnectHold() const
{
  std::optional<int> hold;
  if (!m_use_claims)
    return hold;
  for (const auto& link : m_links)
  {
    if (!link || !link->departure || m_ms - link->departure->raised_ms >= CLAIM_HOLD_MS)
      continue;
    for (int slot = 0; slot < 4; ++slot)
    {
      if (m_links[slot] && !Departed(slot) &&
          (link->last < 0 || link->departure->claimed[slot] != link->last))
        hold = std::min(hold.value_or(link->last), link->last);
    }
  }
  return hold;
}

void Transport::RetryDepartures()
{
  for (auto& link : m_links)
  {
    if (!link || !link->departure)
      continue;
    auto& departure = *link->departure;
    if (departure.retries && m_ms >= departure.next_disconnect_ms)
    {
      const Wire::Message disconnect{link->sync->RemoteMagic(), Wire::Disconnect{}};
      Send(link->peer.slot, Wire::Encode(Wire::Gameplay{{disconnect}}));
      --departure.retries;
      departure.next_disconnect_ms = m_ms + RETRY_MS;
    }
    if (link->history.empty() || m_ms < departure.next_claim_ms ||
        m_ms - departure.raised_ms > CLAIM_TIMEOUT_MS)
      continue;
    const int first = link->last + 1 - static_cast<int>(link->history.size());
    for (int slot = 0; slot < 4; ++slot)
    {
      if (!m_links[slot] || Departed(slot) ||
          (departure.claimed[slot] == link->last && departure.sent[slot] == link->last))
        continue;
      Wire::DisconnectClaim claim{link->handle, first, {link->history.begin(), link->history.end()}};
      const Wire::Message message{m_links[slot]->sync->RemoteMagic(), std::move(claim)};
      Send(slot, Wire::Encode(Wire::Gameplay{{message}}));
      departure.sent[slot] = link->last;
      departure.next_claim_ms = m_ms + RETRY_MS;
    }
  }
}

bool Transport::PollLinks(Scheduler& scheduler)
{
  if (!Synced())
    return false;
  const bool paused = m_last_game_poll_ms && m_ms - *m_last_game_poll_ms > 1000;
  m_last_game_poll_ms = m_ms;
  int slowest = scheduler.Current();
  for (int slot = 0; slot < 4; ++slot)
  {
    if (!m_links[slot])
      continue;
    auto& link = *m_links[slot];
    if (link.departure)
    {
      // The 128-frame claim history can extend beyond the working ring.
      while (link.supplied < link.last && link.supplied < scheduler.InputHorizon())
      {
        const auto& pad = link.history[link.history.size() - (link.last - link.supplied)];
        scheduler.ReceiveInputs(slot, ++link.supplied, std::span(&pad, 1));
      }
      continue;
    }
    DrainInputs(link, slot, scheduler);
    slowest = std::min(slowest, link.supplied);
  }
  // Snapshot before dropping anyone. The result cannot depend on port order.
  const auto timeout = Online::PeerSilenceTimeoutMs(scheduler.Delay());
  for (int slot = 0; slot < 4; ++slot)
  {
    if (!m_links[slot] || Departed(slot))
      continue;
    auto& link = *m_links[slot];
    if (!link.last_input_ms)
      link.last_input_ms = m_ms;
    // Stock gives the mesh time to recover from a local suspension. Grant
    // that grace once per input so repeated long polls still have a deadline.
    if (m_use_claims && paused && !link.pause_granted)
    {
      link.last_input_ms = m_ms;
      link.pause_granted = true;
    }
    // A live peer can be waiting at its prediction limit for the same
    // straggler. Only the links ahead of that straggler get this grace.
    if (m_use_claims && scheduler.Current() - slowest > PREDICTION_WINDOW && link.supplied > slowest)
      link.last_input_ms = std::max(*link.last_input_ms, link.last_packet_ms);
    const auto elapsed = m_ms - *link.last_input_ms;
    if ((m_use_claims ? elapsed > timeout : elapsed >= timeout) &&
        !Drop(slot, &scheduler, true))
      return false;
  }
  RetryDepartures();
  return true;
}

bool Transport::Poll(TimeSync::Clock::time_point now, Scheduler* scheduler)
{
  if (m_cancelled || m_failed)
    return false;
  using namespace std::chrono;
  const auto us = duration_cast<microseconds>(now.time_since_epoch());
  m_ms = duration_cast<milliseconds>(us).count();
  if (!m_first_poll_ms)
    m_first_poll_ms = m_ms;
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
    if (!link || link->departure)
      continue;
    // In singles Control::Tick owns the lobby timeout and queues the leave retries.
    if (!scheduler && (m_use_claims || m_control.Options().links_only))
    {
      const auto timeout = link->heard ? Online::PeerSilenceTimeoutMs(m_control.Options().input_delay) :
                                         Online::PEER_NEVER_HEARD_TIMEOUT_MS;
      if (m_ms - (link->heard ? link->last_packet_ms : *m_first_poll_ms) > timeout)
      {
        // A known player going silent breaks a ready-up like an explicit
        // leave. Never hearing them is a failed initial connect instead.
        if (link->heard && HeardPeer())
          m_silent_peer = slot;
        m_end_reason = fmt::format("P{} timed out before game start", slot + 1);
        return false;
      }
    }
    if (m_ms >= m_next_ping)
      Send(slot, Wire::Encode(Wire::Ping{static_cast<std::uint64_t>(us.count())}));
    if (!link->sync)
      continue;
    if (const auto msg = link->sync->Poll(m_ms))
      Send(slot, Wire::Encode(Wire::Gameplay{{*msg}}));
    if (!link->queue && link->sync->Synced())
    {
      link->queue.emplace(m_magic, link->sync->RemoteMagic());
      if (m_rebind)
        m_rebind->Track(slot, *link->queue);
    }
  }
  if (scheduler && m_magic && !PollLinks(*scheduler))
    return false;
  if (m_ms >= m_next_ping)
    m_next_ping = m_ms + (scheduler ? 1000 : 200);
  m_control.Tick(us);
  bool active = true;
  for (auto& event : m_control.TakeEvents())
  {
    using Kind = ControlEvent::Kind;
    if (event.kind == Kind::Desync)
      m_peer_desync = event.end.end_frame;
    if (event.kind == Kind::PeerLeft || (scheduler && event.kind == Kind::Desync) ||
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
    const auto first = m_piece++;
    for (int slot = 0; slot < 4; ++slot)
    {
      if (!m_links[slot] || Departed(slot))
        continue;
      const bool small = m_control.Remote(slot).small_pieces;
      for (const auto& packet : Wire::EncodeControl(json, m_id, small, first))
        Send(slot, packet);
    }
  }
}

void Transport::ConfigureSender(Suggest::Sender& sender) const
{
  for (const auto& link : m_links)
    if (link)
      sender.SetPeer(link->peer, m_control.Remote(link->peer.slot).suggestions,
                     link->queue.has_value(), m_cancelled || link->departure.has_value());
}

void Transport::SendSuggestion(int port, const Wire::SuggestionBytes& packet)
{
  // Send immediately on the punched socket. Loss is harmless and never
  // disconnects the game. Only the atomic cancellation flag crosses threads.
  if (!m_cancelled)
    Send(port, Wire::Bytes(packet.begin(), packet.end()));
}

void Transport::PollInputs(TimeSync::Clock::time_point now, Scheduler& scheduler)
{
  if (m_cancelled || m_failed)
    return;
  using namespace std::chrono;
  m_ms = duration_cast<milliseconds>(now.time_since_epoch()).count();
  for (int count = 0; count < 256; ++count)
  {
    const auto packet = m_receive();
    if (!packet)
      break;
    if (!Receive(*packet, &scheduler))
    {
      m_failed = true;
      return;
    }
  }
  if (m_use_claims)
  {
    m_sleep_poll = true;
    m_failed = !PollLinks(scheduler);
    return;
  }
  // Singles drain here, but keep the base RTT and check silence only at loop top.
  for (int slot = 0; slot < 4; ++slot)
  {
    auto& link = m_links[slot];
    if (link && link->queue)
      DrainInputs(*link, slot, scheduler);
  }
}

// Both polls (the loop top's and the throttle sleep's) take the peer's inputs here. The sleep's
// often takes all of them (0.9.943's and 0.9.944's first live matches: the peer's inputs came
// before the loop top), so it too keeps the silence deadline off, and it takes them only up to
// the horizon, as ReceiveInputs drops anything past it.
void Transport::DrainInputs(Link& link, int slot, Scheduler& scheduler)
{
  const auto inputs = link.queue->Drain(scheduler.InputHorizon());
  if (m_rebind && !inputs.pads.empty())
    m_rebind->Track(slot, *link.queue);
  scheduler.ReceiveInputs(slot, inputs.start_frame, inputs.pads);
  if (!inputs.pads.empty())
  {
    link.last_input_ms = link.last_packet_ms = m_ms;
    link.pause_granted = false;
    if (m_use_claims)
    {
      Remember(link, inputs.pads);
      link.supplied = link.last;
    }
  }
}

bool Transport::Push(int frame, const Pad& input)
{
  for (auto& link : m_links)
    if (link && !link->departure &&
        (!link->queue || !link->queue->Push(frame, input, m_use_claims)))
      return false;
  return true;
}

bool Transport::Flush(int port, std::int8_t advantage, std::optional<Health> health)
{
  if (port < 0 || port >= 4 || !m_links[port] || Departed(port) || !m_links[port]->queue)
    return false;
  auto& queue = *m_links[port]->queue;
  for (const auto& packet : queue.Flush(m_ms, advantage, m_control.Remote(port).bundles, health))
    Send(port, packet);
  return true;
}

PadRules RulesForGame(const Control& control, std::uint8_t ports)
{
  // The guest mask must cover the original roster, even if a port later drops.
  if (ports != control.Ports())
    return {};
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
        m_peers[port].suggestions.emplace(UsesDepartureClaims(rules.ports));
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

void Scheduler::PeerLeft(int port)
{
  if (!Remote(port))
    return;
  m_sync.Remove(port);
  if (m_sender)
    m_transport.ConfigureSender(*m_sender);
  const int first_gone = m_peers[port].received + 1;
  if (first_gone < m_current && (m_wrong < 0 || first_gone < m_wrong))
    m_wrong = first_gone;
}

void Scheduler::ReceiveSuggestion(int port, const Wire::Suggestion& suggestion)
{
  if (Remote(port) && !m_transport.Departed(port) && !m_transport.DisconnectHold() &&
      m_peers[port].suggestions)
    m_peers[port].suggestions->Receive(suggestion);
}

bool Scheduler::Remote(int port) const
{
  return port >= 0 && port < 4 && port != m_local && (m_rules.ports & (1 << port));
}

int Scheduler::Confirmed() const
{
  int frame = std::min(m_pushed, m_transport.DisconnectHold().value_or(m_pushed));
  for (int port = 0; port < 4; ++port)
    if (Remote(port) && !m_transport.Departed(port))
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
      ++m_stats.peer_inputs;
      if (m_stats.first_input_ms < 0)
        m_stats.first_input_ms = SinceStartMs();
    }
    ++first;
  }
}

void Scheduler::ReceiveAck(int port, int frame, std::int8_t advantage)
{
  if (Remote(port) && !m_transport.Departed(port) && frame > m_peers[port].acked && frame <= m_pushed)
  {
    m_peers[port].acked = frame;
    m_peers[port].advantage = advantage;
    ++m_stats.peer_acks;
    if (m_stats.first_ack_ms < 0)
      m_stats.first_ack_ms = SinceStartMs();
  }
}

double Scheduler::SinceStartMs() const
{
  return m_started ? std::chrono::duration<double, std::milli>(m_now - *m_started).count() : 0.0;
}

void Scheduler::ReceiveHealth(int port, Health health)
{
  if (!Remote(port) || health.frame < 0 || health.frame < m_health_through - 100 ||
      health.frame > m_current + PREDICTION_WINDOW)
    return;
  auto& slot = m_health[health.frame % m_health.size()];
  if (slot.frame != health.frame)
  {
    slot = {};
    slot.frame = health.frame;
  }
  slot.compared[port] = false;
  slot.remote[port] = health.checksum;
  if (health.frame > m_health_through)
    return;
  if (!UsesDepartureClaims(m_rules.ports))
    CheckHealth(health.frame);
  else
    // GekkoNet keeps the last report per source/frame until its next integrity check.
    m_first_pending_health = std::min(m_first_pending_health, health.frame);
}

bool Scheduler::CheckHealth(int frame)
{
  auto& slot = m_health[frame % m_health.size()];
  if (slot.frame != frame || !slot.sampled)
    return true;
  for (int port = 0; port < 4; ++port)
  {
    const auto crc = slot.remote[port];
    if (!crc || std::exchange(slot.compared[port], true))
      continue;
    ++m_stats.health_compared;
    ++m_stats.peer_health[port].compared;
    if (*crc != slot.local.crc)
    {
      m_mismatch = frame;
      return false;
    }
    ++m_stats.health_equal;
    ++m_stats.peer_health[port].equal;
    m_stats.last_health_frame = frame;
  }
  return true;
}

void Scheduler::Complete()
{
  const int frame = m_cursor - 1;
  Observation obs = m_machine.Observe();
  m_guest_frame = obs.checksum.game_frame;
  auto& slot = m_health[frame % m_health.size()];
  if (slot.frame != frame)
  {
    slot = {};
    slot.frame = frame;
  }
  slot.local = obs.checksum;
  slot.sampled = obs.sampled;
  slot.remaining = obs.remaining;

  auto result = m_frames[frame % m_frames.size()].result;
  // The timer still reads zero during a sudden-death KO. Only adjudicate the
  // original game set, using the rollback state for this pass.
  if (obs.game_set && result.sudden_death == 0 && result.set_frame < 0)
    m_machine.ResolveTimeout(obs);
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
  if (UsesDepartureClaims(m_rules.ports) && obs.local_quit && result.local_quit_frame < 0)
    result.local_quit_frame = frame;
  if (result.set_frame < 0 && (set || obs.quit))
  {
    result.set_frame = frame;
    result.quit = !set;
    result.winner = obs.winner;
    result.ledge = obs.ledge;
  }
  m_frames[m_cursor % m_frames.size()].result = result;
  m_completed = false;
}

SchedulerStats Scheduler::Stats() const
{
  SchedulerStats stats = m_stats;
  stats.delay = m_delay;
  stats.frames_ahead = m_sync.FramesAhead();
  stats.speed = m_speed;
  stats.following = m_sync.Following();
  stats.peer_fps = m_sync.PeerFps();
  stats.avg_local = m_sync.AverageLocal();
  stats.avg_remote = m_sync.AverageRemote();
  stats.catch_up_left = m_sync.CatchUpLeft();
  stats.burst_ms_per_frame = m_burst_ms_per_frame;
  stats.suggest_local = m_stats.suggest_local || m_sender.has_value();
  if (m_sender)
    stats.sent = m_sender->Stats();
  bool any = false;
  for (int port = 0; port < 4; ++port)
  {
    if (!Remote(port))
      continue;
    const auto& peer = m_peers[port];
    const auto& status = m_control.Remote(port);
    auto& link = stats.peer_health[port];
    link.remote = true;
    link.input = peer.received;
    link.ack = peer.acked;
    link.departed = m_transport.Departed(port);
    link.suggestions = status.suggestions;
    link.bundles = status.bundles;
    link.small_pieces = status.small_pieces;
    if (!link.departed)
    {
      stats.min_ack = any ? std::min(stats.min_ack, peer.acked) : peer.acked;
      any = true;
      if (status.suggestions)
        stats.suggestion_ports |= 1u << port;
    }
    if (!peer.suggestions)
      continue;
    const auto& r = peer.suggestions->Stats();
    link.received_suggestions = r.received;
    stats.received.received += r.received;
    stats.received.stale += r.stale;
    stats.received.changed += r.changed;
    stats.received.checked += r.checked;
    stats.received.wrong += r.wrong;
    stats.received.helped += r.helped;
    stats.received.hurt += r.hurt;
    stats.received.worse += r.worse;
    stats.received.ignored += r.ignored;
  }
  return stats;
}

void Scheduler::PrepareRecovery()
{
  const int last = m_current - PREDICTION_WINDOW - 1;
  const int first = std::max(0, last - RECOVERY_WINDOW + 1);
  std::vector<RecoveryFrame> frames;
  for (int f = first; f <= last; ++f)
  {
    const auto& slot = m_health[f % m_health.size()];
    frames.push_back(slot.frame == f ? RecoveryFrame{slot.local, slot.remaining} : RecoveryFrame{});
  }
  m_control.Recover(first, std::move(frames));
}

Step Scheduler::Finish(bool left, bool desync)
{
  // The sender's counts outlive it for the end-of-match line.
  if (m_sender)
  {
    m_stats.sent = m_sender->Stats();
    m_stats.suggest_local = true;
  }
  m_sender.reset();
  const auto& result = m_frames[m_cursor % m_frames.size()].result;
  m_outcome = Outcome{{m_current, desync || left ? -1 : result.winner, desync, left},
                      m_guest_frame, result.set_frame, result.quit, m_mismatch,
                      left && result.set_frame >= 0 && Confirmed() >= result.set_frame &&
                          (m_wrong < 0 || m_wrong > result.set_frame)};
  m_outcome->ledge = result.ledge;
  if (m_outcome->final_before_leave && m_current - result.set_frame < int(m_frames.size()))
  {
    const auto& set = m_frames[result.set_frame % m_frames.size()].inputs;
    const auto applied = NormalizePads(set, m_rules, result.set_frame);
    for (int port = 0; port < 4; ++port)
      if (applied.gone[port])
        m_outcome->gone_at_set |= static_cast<std::uint8_t>(1u << port);
  }
  if (desync)
  {
    const auto& local = m_health[m_mismatch % m_health.size()].local;
    DesyncParts parts;
    parts.rng = local.rng;
    parts.fighters = local.fighters;
    parts.fighters_crc = local.fighters_crc;
    m_control.Desync(m_mismatch, &parts);
    PrepareRecovery();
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

bool Scheduler::Send(bool early_rollback)
{
  if (m_sender)
    m_transport.ConfigureSender(*m_sender);
  const int target = m_current + m_delay;
  const bool between_polls = m_sample_due.has_value();
  // m_current stays fixed throughout the burst. Only hold back the single new pad, never
  // the prefix, a pad needed to run now, or the poll's ACKs, health and retransmissions.
  if (early_rollback && m_delay > 0 && m_pushed + 1 == target && !m_waited &&
      m_mismatch < 0 && m_current - Confirmed() <= PREDICTION_WINDOW)
    m_sample_due = m_machine.DeferSample();
  else
    m_sample_due.reset();
  const bool fresh = !m_sample_due && m_pushed < target;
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
  // A later poll can report a corrected CRC even for an already compared frame.
  for (int frame = m_first_pending_health; frame <= m_health_through; ++frame)
    CheckHealth(frame);
  m_first_pending_health = INT_MAX;
  std::optional<Health> health;
  const int safe = m_current - PREDICTION_WINDOW - 1;
  if (safe > m_health_through)
  {
    m_health_through = safe;
    const auto& slot = m_health[safe % m_health.size()];
    if (slot.frame == safe && slot.sampled)
    {
      health = Health{safe, slot.local.crc};
      CheckHealth(safe);
    }
  }
  for (int port = 0; port < 4; ++port)
  {
    if (!Remote(port) || m_transport.Departed(port))
      continue;
    const auto& peer = m_peers[port];
    const auto advantage = Advantage(m_current, peer.received, m_delay);
    // Like Gekko, record a between-poll send's advantage once the next poll has drained inputs.
    if (!between_polls && (fresh || m_sync_pending))
      m_sync.Sample(port, m_sync_pending ? m_pushed : first, advantage, peer.advantage);
    if (!m_transport.Flush(port, advantage, health))
      return false;
  }
  m_sync_pending = between_polls && fresh;
  return true;
}

Step Scheduler::Run()
{
  // A load or save can itself cross the deadline. Check again before running guest code.
  if (m_sample_due && m_machine.SampleTime() >= *m_sample_due && !Send())
    return Finish(true, false);
  auto& inputs = m_frames[m_cursor % m_frames.size()].inputs;
  for (int port = 0; port < 4; ++port)
  {
    auto& peer = m_peers[port];
    if (!Remote(port) || m_cursor <= peer.received)
      continue;
    if (m_transport.Departed(port))
    {
      inputs[port] = {};
      Gprb::PeerData::SetGoneMarker(inputs[port].data());
      continue;
    }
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
  {
    ++m_stats.resimulated;
    return Step::Resimulate;
  }
  m_current = m_cursor;
  ++m_stats.frames;
  m_stats.waited_frames += std::exchange(m_waited, false);
  return Step::Run;
}

int Scheduler::RollbackFramesPending(TimeSync::Clock::time_point now)
{
  if (m_in_update || m_outcome || !m_valid || m_replaying || m_cursor < m_current)
    return 0;
  m_now = now;
  m_transport.PollInputs(now, *this);
  return m_wrong >= 0 ? m_current - m_wrong : 0;
}

Step Scheduler::Update(TimeSync::Clock::time_point now)
{
  m_in_update = true;
  const Step step = UpdateInner(now);
  m_in_update = false;
  return step;
}

Step Scheduler::UpdateInner(TimeSync::Clock::time_point now)
{
  m_now = now;
  if (!m_started)
    m_started = now;
  if (m_outcome)
    return Step::Ended;
  if (!m_valid)
    return Step::Error;
  if (m_sample_due && now >= *m_sample_due && !Send())
    return Finish(true, false);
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
    if (m_burst_start && m_burst_frames > 0)
    {
      const double ms =
          std::chrono::duration<double, std::milli>(now - *m_burst_start).count();
      m_stats.rollback_ms += ms;
      m_stats.rollback_ms_max = std::max(m_stats.rollback_ms_max, ms);
      m_burst_ms_per_frame += (ms / m_burst_frames - m_burst_ms_per_frame) * 0.25;
    }
    m_burst_start.reset();
    // A short burst leaves slack. Wait only for the original deadline, outside the cost estimate.
    if (m_sample_due)
    {
      now = m_now = m_machine.SampleTime(*m_sample_due);
      if (!Send())
        return Finish(true, false);
    }
  }
  const auto& result = m_frames[m_cursor % m_frames.size()].result;
  if (result.set_frame >= 0 && m_current >= result.set_frame + END_TAIL_FRAMES)
    return Finish(false, false);
  const bool early_rollback = m_wrong >= 0;
  if (!m_transport.Poll(now, this) || !Send(early_rollback && m_wrong >= 0))
  {
    if (const auto frame = m_transport.PeerDesync())
    {
      if (m_sender)
      {
        m_stats.sent = m_sender->Stats();
        m_stats.suggest_local = true;
      }
      m_sender.reset();
      PrepareRecovery();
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
    ++m_stats.rollbacks;
    m_stats.max_depth = std::max(m_stats.max_depth, m_current - m_wrong);
    m_burst_start = now;
    m_burst_frames = m_current - m_wrong;
    m_cursor = m_wrong;
    m_wrong = -1;
    m_replaying = true;
    m_machine.Resimulate(true);
    return Run();
  }
  // Like game set, a local pause quit can be erased by a replay. Let a
  // whole-game ending take precedence, and never leave on a predicted quit.
  if (result.local_quit_frame >= 0 && result.set_frame < 0 &&
      m_current >= result.local_quit_frame + END_TAIL_FRAMES &&
      Confirmed() >= result.local_quit_frame)
  {
    m_transport.Leave();
    const auto step = Finish(true, false);
    m_outcome->quit_left = true;
    return step;
  }
  if (m_current - Confirmed() > PREDICTION_WINDOW)
  {
    m_waited = true;
    return Step::Wait;
  }
  // Her start-of-match hard sync (HardTimeSync): the side ahead holds, polling, so the gap closes in
  // frames instead of the speed trim's seconds of rollbacks on nearly every frame.
  if (m_hard_sync_until)
  {
    if (now < *m_hard_sync_until)
    {
      m_waited = true;
      return Step::Wait;
    }
    m_stats.hard_sync_ms +=
        std::chrono::duration<double, std::milli>(now - *m_hard_sync_start).count();
    m_hard_sync_until.reset();
    m_machine.ResetThrottle();
  }
  else if (m_current > 0 && m_current <= HARD_SYNC_UNTIL && m_current % HARD_SYNC_INTERVAL == 0 &&
           m_current != m_last_hard_sync)
  {
    m_last_hard_sync = m_current;
    const double offset_us = m_sync.FramesAhead() * TimeSync::FRAME_US;
    if (offset_us > SYNC_T1_US)
    {
      const int frames = std::min(
          static_cast<int>((offset_us - SYNC_T1_US) / TimeSync::FRAME_US) + 1, HARD_SYNC_MAX_FRAMES);
      m_hard_sync_start = now;
      m_hard_sync_until = now + std::chrono::microseconds(
                                    static_cast<std::int64_t>(frames * TimeSync::FRAME_US));
      ++m_stats.hard_syncs;
      m_waited = true;
      return Step::Wait;
    }
  }
  // Late, as her own_late: a first run that starts more than 2 ms after its slot (the previous
  // first run plus one frame at this speed), unless a wait for the peer, a rollback or a catch-up
  // frame moved it. The throttle's behind-schedule time is not used: with loop-top pacing and the
  // frame-end present it read late on ~98% of frames at a steady 59 fps (m2c full2), and the
  // "behind" that follows from it made stock follow this seat's speed and run ahead of it.
  bool late = false;
  if (m_last_first_run && !m_after_rollback && !m_advanced && !m_waited)
  {
    const auto slot = std::chrono::microseconds(
        static_cast<std::int64_t>(TimeSync::FRAME_US / std::max(m_speed, 0.25)) + LATE_US);
    late = now - *m_last_first_run > slot;
  }
  m_last_first_run = now;
  m_stats.late_frames += late;
  const auto link = m_transport.Timing();
  // Control samples only declared duels, where the worst link is the sole peer.
  if (m_current >= HARD_SYNC_UNTIL &&
      m_control.CheckQuality(m_current, std::chrono::duration_cast<std::chrono::microseconds>(
                                           now.time_since_epoch()), link.ping_ms, m_stats.late_frames))
    return Finish(true, false);
  const Pace pace = m_sync.Update(m_current, now, m_delay, link, late);
  m_advanced = pace.advance;
  m_stats.advances += pace.advance;
  m_after_rollback = false;
  m_speed = pace.speed;
  m_machine.Adjust(pace);
  if (m_current % 30 == 0)
    m_control.SetPerformance(pace.behind, 0);
  return Run();
}
}  // namespace Orca::BoProto
