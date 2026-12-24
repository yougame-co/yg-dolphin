// Rooms transports entries and decisions. The local owner chooses, the member
// supplies its authenticated inbox and the two computers arrange a private link.
// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitPoolYouGame.h"

#include <filesystem>
#include <fstream>
#include <memory>

#if OMC_KIT_YG_POOL
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "OmcKitPoolInternal.h"
#include "../../src/evidence.h"
#include "omc/identity.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>
#include <yougame_pool.hpp>
#endif

namespace OmcKitPool
{
namespace
{
#if OMC_KIT_YG_POOL
using detail::Quote;
using detail::Wire;
using Bytes = std::vector<uint8_t>;
using Member = yougame::PoolMember;

// All host fields have already passed the native wire and signature checks.
// Use the SDK getters for projection, never sign an incoming JSON spelling.
std::string Field(const char* json, const std::string& path)
{
  const long size = yg_json_string(json, path.c_str(), nullptr, 0);
  if (size <= 0)
    return {};
  std::string value(size, '\0');
  yg_json_string(json, path.c_str(), value.data(), value.size() + 1);
  return value;
}

int64_t Number(const char* json, const std::string& path)
{
  double value = 0;
  if (!yg_json_number(json, path.c_str(), &value) || !(std::abs(value) <= 9007199254740991.0))
    return 0;
  return static_cast<int64_t>(value);
}

bool Flag(const char* json, const std::string& path)
{
  int value = 0;
  return yg_json_bool(json, path.c_str(), &value) && value;
}

Entry Listing(const char* json, const std::string& path = {})
{
  return {Field(json, path + "ID"), Field(json, path + "Owner"), Field(json, path + "Declaration"),
          Field(json, path + "Region"), Number(json, path + "Rating"), Number(json, path + "Seq"),
          Number(json, path + "Until"), Flag(json, path + "Withdraw")};
}

Offer Roster(const char* json, const std::string& path = {})
{
  return {Field(json, path + "ID"), Field(json, path + "Member"),
          {Listing(json, path + "Roster.0."), Listing(json, path + "Roster.1.")},
          Number(json, path + "Until")};
}

Bytes Decode(std::string_view encoded)
{
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  Bytes result;
  unsigned acc = 0, bits = 0;
  for (char c : encoded)
  {
    if (c == '=')
      break;
    const auto digit = alphabet.find(c);
    if (digit == alphabet.npos)
      return {};
    acc = (acc << 6) | unsigned(digit);
    bits += 6;
    if (bits >= 8)
      result.push_back(uint8_t(acc >> (bits -= 8)));
  }
  return result;
}

template <class T>
std::string Hex(const T& bytes)
{
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  for (uint8_t byte : bytes)
  {
    result += digits[byte >> 4];
    result += digits[byte & 15];
  }
  return result;
}

class Native final : public Service
{
public:
  Native(YouGame config, const yg_pool_api* api)
      : cfg(std::move(config)), api(api), name(cfg.game + ":" + cfg.service),
        registered(!cfg.owner_post) {}
  ~Native() override { Shutdown(); }

  int64_t Now() override
  {
    using namespace std::chrono;
    return cfg.now ? cfg.now() : duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  }
  std::optional<Entry> Select(std::string_view target, const OmcKit::Admission& queued) override
  {
    const std::string text(target);
    const auto pool = Field(text.c_str(), "pool");
    // The stock Qt action calls Find() with the empty unranked target.
    const auto mode = target == "{}" ? "unranked" : Field(text.c_str(), "mode");
    if (mode != cfg.mode || (!pool.empty() && pool != cfg.pool) ||
        Flag(text.c_str(), "ranked"))
      return {};
    admission = queued;
    failed = false;
    return Entry{"", name, cfg.declaration, cfg.region, cfg.rating};
  }
  std::optional<Profile> Describe(const Entry& e) override { return cfg.describe(e); }
  PublicBytes PublicKey(std::string_view owner) override { return cfg.key(owner).value_or(PublicBytes{}); }
  Signature Sign(std::string_view bytes) override { return cfg.sign(bytes); }
  bool SignedExit() const override { return true; }
  bool Failed() const override { return failed; }

  bool Open(const Entry& entry, bool restore)
  {
    ReleaseLink();
    seat = entry;
    chosen.reset();
    inbox = {};
    committed.clear();
    choices.clear();
    candidates.clear();
    cursor.clear();
    listing = pending = claimed = recovering = false;
    next_list = next_read = next_start = retry_entry = 0;
    if (!restore)
    {
      if (omc_key_new(&session))
        return false;
      suffix.clear();
      voucher.clear();
    }
    yg_pool_config c{};
    c.game = cfg.game.c_str();
    c.service = cfg.service.c_str();
    c.mode = cfg.mode.c_str();
    c.pool = cfg.pool.c_str();
    c.channel = cfg.channel.c_str();
    c.declaration = cfg.declaration.c_str();
    c.profile = admission.profile.c_str();
    c.fingerprint = admission.fingerprint.c_str();
    c.seat = seat.id.c_str();
    c.session_seed = session.secret;
    c.guest = cfg.guest;
    c.ctx = &cfg;
    c.key = [](void* ctx, const char* owner, unsigned char* out) {
      const auto key = static_cast<YouGame*>(ctx)->key(owner);
      if (!key)
        return 0;
      std::copy(key->begin(), key->end(), out);
      return 1;
    };
    c.sign = [](void* ctx, const char* bytes, size_t size, unsigned char* out) {
      const auto signature = static_cast<YouGame*>(ctx)->sign({bytes, size});
      std::copy(signature.begin(), signature.end(), out);
      return 1;
    };
    if (cfg.owner_post)
      c.owner_post = [](void* ctx, const char* url, const char* body) {
        return int(static_cast<YouGame*>(ctx)->owner_post(url, body));
      };
    member = std::make_unique<Member>(c, api);
    if (!*member)
      return Error(member->Error());
    if (!restore && !registered && !member->Register())
      return Error(member->Error());
    return true;
  }

  void Post(std::string_view path, std::string_view owner, std::string body, Signature sig) override
  {
    if (path == "/entries")
    {
      const auto entry = Listing(body.c_str());
      if (entry.id != seat.id)
      {
        const auto mode = Describe(entry);
        if (mode && mode->players > 2)
        {
          failed = true;
          Error("needs_omc1");
          return;
        }
      }
      if (entry.id != seat.id && !Open(entry, false))
      {
        failed = true;
        return;
      }
      if (entry.withdraw && claimed && chosen)
        member->Post("/cancel", name, Quote(chosen->id));
      seat = entry;
      listing = false;
      candidates.clear();
      cursor.clear();
      publication = std::move(body);
      proof = sig;
      retry_entry = 0;
      if (registered)
        Publish();
      return;
    }
    if (path == "/exit" || path == "/didnt-start")
    {
      ReleaseLink();
      release = path;
      release_body = body;
      release_sig = sig;
      retry_release = 0;
    }
    if (!member->Post(path, owner, body, sig.data()))
    {
      Error(member->Error());
      retry_release = Now() + 1000;
    }
  }

  void Publish()
  {
    retry_entry = 0;
    if (!member->Post("/entries", name, publication, proof.data()))
      retry_entry = Now() + 1000;
  }

  void Choose(const Offer& offer, Signature signature) override
  {
    chosen = offer;
    candidates.clear();
    cursor.clear();
    choices.clear();
    claimed = false;
    next_read = Now() + 250;
    if (local.contains(offer.id))
      cfg.send({Mail::Proposal, offer, seat.id, {}});
    member->Choose(Wire(offer), signature.data());
    Drain();
  }
  void Reply(const Offer& offer, std::string_view reason) override
  {
    member->Reply(Wire(offer), reason);
    Drain();
  }
  void Recover(std::string_view id, int64_t until, Signature sig) override
  {
    if (!recovering)
      recovering = member->Recover(id, until, sig.data());
  }

  // Only the original proposer submits a claim, and only with the two
  // signatures on this exact offer. Rooms independently verifies each one.
  void Choice(const Mail& mail)
  {
    if (!chosen || *chosen != mail.offer || claimed || !local.contains(chosen->id) ||
        Now() >= chosen->until || Decode(mail.value).size() != 64 ||
        std::none_of(chosen->roster.begin(), chosen->roster.end(),
                     [&](const Entry& e) { return e.id == mail.seat; }))
      return;
    choices[mail.seat] = mail.value;
    if (choices.size() == 2)
    {
      const auto& a = *choices.begin();
      const auto& b = *choices.rbegin();
      const auto grants = "{" + Quote(a.first) + ":" + Quote(a.second) + "," +
                          Quote(b.first) + ":" + Quote(b.second) + "}";
      claimed = member->Post("/claims", name, Wire(*chosen), nullptr, grants);
    }
  }

  void Listings(const yg_pool_event& event)
  {
    pending = false;
    if (!listing || chosen || locked || seat.withdraw)
      return;
    cursor = event.next;
    // The SDK validates every key as a 32-hex alias equal to the entry ID.
    // Enumerate those object keys, then project the entries via yg_json_*.
    const std::string_view page(event.body);
    for (size_t i = 0; (i = page.find('"', i)) != page.npos; )
    {
      const auto end = page.find('"', ++i);
      if (end == page.npos)
        break;
      const auto key = page.substr(i, end - i);
      i = end + 1;
      const auto colon = page.find_first_not_of(" \t\r\n", i);
      if (key.size() != 32 || colon == page.npos || page[colon] != ':' || key == seat.id)
        continue;
      const auto peer = Listing(event.body, std::string(key) + ".");
      const int64_t now = Now();
      if (peer.id != key || peer.withdraw || peer.until <= now || seat.until <= now)
        continue;
      char id[33];
      if (omc_random_id(id))
        continue;
      Offer offer{id, name, {seat, peer}, std::min({now + 4500, seat.until, peer.until})};
      candidates.push_back(std::move(offer));
    }
    // Rank the entire page set together. Incoming private offers still go
    // straight to the owner, including while the cursor is in flight.
    if (cursor.empty())
    {
      for (auto& offer : candidates)
      {
        local.insert(offer.id);
        inbox.offers.push_back(std::move(offer));
      }
      candidates.clear();
    }
    next_list = cursor.empty() ? Now() + 500 : 0;
  }

  void Decision(const char* json)
  {
    Claim decision{Roster(json, "Offer."), Field(json, "Status"), {}, Field(json, "Reason")};
    if (!chosen || decision.offer != *chosen)
      return;
    for (const auto& e : decision.offer.roster)
    {
      const auto bytes = Decode(Field(json, "Votes." + e.id));
      if (bytes.size() == 64)
        std::copy(bytes.begin(), bytes.end(), decision.votes[e.id].begin());
    }
    if (decision.status == "held")
    {
      if (!committed.empty() || (inbox.claim && inbox.claim->status != "held"))
        return;
      if (claimed && !locked)
        cfg.send({Mail::Held, *chosen, seat.id, {}});
    }
    else if (decision.status == "committed")
    {
      committed = Decode(Field(json, "Ticket"));
      listing = false;
    }
    else
    {
      chosen.reset();
      claimed = false;
      ReleaseLink();
      committed.clear();
    }
    inbox.claim = std::move(decision);
  }

  void Deliver(const yg_pool_event& e)
  {
    if (e.kind == YG_POOL_RECOVER)
      recovering = false;
    if (e.kind == YG_POOL_LIST)
      pending = false;
    if (e.error[0])
    {
      const auto retry = Now() + 1000;
      if (e.kind == YG_POOL_REGISTER)
        failed = true;
      if (e.kind == YG_POOL_ENTRY && !listing)
      {
        if (e.status == 403 || e.status == 400)
          failed = true;
        else if (e.status != 409)
          retry_entry = retry;
      }
      if (e.kind == YG_POOL_LIST)
        next_list = retry;
      if (e.kind == YG_POOL_STARTED)
      {
        next_start = retry;
        if (!e.status || e.status == 429 || e.status >= 500)
          member->RetryStart();
      }
      if (e.kind == YG_POOL_EXIT || e.kind == YG_POOL_DIDNT_START)
        retry_release = retry;
      if (!(e.kind == YG_POOL_RECOVER && e.status == 404 && !locked))
        Error(e.error);
      return;
    }
    switch (e.kind)
    {
    case YG_POOL_REGISTER:
      break;  // queued only. Registered checks the owner response.
    case YG_POOL_ENTRY:
      if (publication == e.body)
      {
        suffix = e.identity_suffix;
        voucher = e.voucher;
        listing = !seat.withdraw;
        retry_entry = 0;
      }
      break;
    case YG_POOL_LIST:
      Listings(e);
      break;
    case YG_POOL_OFFER:
      inbox.offers.push_back(Roster(e.body));
      break;
    case YG_POOL_CHOOSE:
    {
      Mail mail{Mail::Choice, Roster(e.body), seat.id, e.signature};
      if (local.contains(mail.offer.id))
        Choice(mail);
      else
        cfg.send(mail);
      break;
    }
    case YG_POOL_REPLY:
      cfg.send({Mail::Reason, Roster(e.body), seat.id, e.reason});
      break;
    case YG_POOL_EXIT:
    case YG_POOL_DIDNT_START:
      release.clear();
      break;
    default:
      Decision(e.body);
      break;
    }
  }

  void Drain()
  {
    member->Read([&](const yg_pool_event& e) { Deliver(e); });
    if (retry_release && Now() >= retry_release && !release.empty() &&
        member->Post(release, name, release_body, release_sig.data()))
      retry_release = 0;
    if (retry_entry && Now() >= retry_entry && seat.until > Now())
      Publish();
  }

  Inbox Read(const Entry&) override
  {
    if (!member || !*member)
      return {};
    if (!registered && !locked)
    {
      if (const auto result = cfg.owner_result())
      {
        registered = member->Registered(result->first, result->second);
        if (!registered)
        {
          failed = true;
          Error(member->Error());
          return {};
        }
        Publish();
      }
    }
    const auto now = Now();
    if (!locked && chosen && now >= chosen->until)
    {
      // Independent jitter breaks a split choice when both peers proposed
      // at once. It only delays our next proposal, never an incoming one.
      char random[33];
      if (!omc_random_id(random))
      {
        unsigned delay = 0;
        std::from_chars(random, random + 3, delay, 16);
        next_list = now + delay % 750;
      }
      chosen.reset();
      claimed = false;
    }
    if (!chosen)
      local.clear();
    Drain();
    if (listing && !locked && !seat.withdraw && now < seat.until)
    {
      for (const auto& mail : cfg.receive(seat))
      {
        if (mail.offer.roster.size() != 2)
        {
          Error("needs_omc1");
          continue;
        }
        if (mail.kind == Mail::Proposal && !chosen)
          member->Offer(Wire(mail.offer));
        else if (chosen && mail.offer == *chosen && mail.seat != seat.id)
        {
          if (mail.kind == Mail::Choice)
            Choice(mail);
          if (mail.kind == Mail::Held)
            next_read = 0;
          if (mail.kind == Mail::Reason && claimed)
            member->Post("/cancel", name, Quote(chosen->id));
        }
      }
      Drain();
      if (chosen && !recovering && now >= next_read)
      {
        // A lost held notice must not strand the other owner. A 404 before
        // the proposal has been claimed is normal, and never a release.
        recovering = member->Recover(chosen->id, now + 10000);
        next_read = now + 500;
      }
      if (!chosen && !pending && now >= next_list)
        pending = member->List(now + 10000, cursor);
    }
    return std::exchange(inbox, {});
  }

  void Idle() override
  {
    if (member && *member)
      Drain();
  }
  void Shutdown() override
  {
    ReleaseLink();
    member.reset();
  }

  std::optional<Go> TakeGo(const Offer& offer) override
  {
    if (!chosen || offer != *chosen || committed.empty() || Now() < next_start)
      return {};
    const int machine = offer.roster[0] == seat ? 0 : 1;
    omc_ticket ticket{};
    if (committed.size() > 1024 ||
        omc_ticket_check(committed.data(), committed.size(), cfg.issuer.data(), Now() / 1000) ||
        omc_ticket_read(&ticket, committed.data(), committed.size()) ||
        std::strcmp(ticket.matchmaker, "staging.yougame.co") || ticket.profile != admission.profile ||
        ticket.mode != cfg.mode || Hex(ticket.fingerprint) != admission.fingerprint ||
        ticket.n_seats != 2 || ticket.seats[0].machine != 0 || ticket.seats[1].machine != 1 ||
        ticket.seats[0].seat || ticket.seats[1].seat ||
        Hex(ticket.seats[machine].player) != suffix.substr(0, 64))
    {
      failed = true;
      Error("Invalid joint pool ticket");
      return {};
    }
    if (!connection)
      connection = cfg.connect(offer, committed);
    if (!connection)
      return {};
    const auto started = member->TakeGo(Wire(offer), [&](const yg_pool_event& e) { Deliver(e); });
    if (!started || !connection || Decode(Field(started->c_str(), "Ticket")) != committed)
      return {};
    std::string text = "OMC_MACHINE=" + std::to_string(machine) + "\nOMC_MODE=" + cfg.mode +
        "\nOMC_SECRET=" + Hex(connection->secret) + "\nOMC_TICKET_ID=" + Hex(ticket.id) +
        "\nOMC_FINGERPRINT=" + admission.fingerprint + "\nOMC_IDENTITY=" + Hex(session.secret) +
        suffix + "\nOMC_SIGNED_TICKET=" + Hex(committed) + "\n";
    if (!voucher.empty())
      text += "OMC_VOUCHER=" + voucher + "\n";
    Go go;
    go.ticket.assign(text.begin(), text.end());
    go.link = connection->link;
    connection.reset();
    return go;
  }

  // The journal includes the original driver session and delegation. Never
  // send it on the private exchange, nor put it in a replay or search log.
  std::string Record(const Reservation& r) const
  {
    return "{\"seat\":" + Wire(r.seat) + ",\"offer\":" + Wire(r.offer) +
        ",\"profile\":" + Quote(r.admission.profile) + ",\"fp\":" + Quote(r.admission.fingerprint) +
        ",\"engine\":" + Quote(r.admission.engine_release) + ",\"mode\":" + Quote(cfg.mode) +
        ",\"pool\":" + Quote(cfg.pool) + ",\"channel\":" + Quote(cfg.channel) +
        ",\"since\":" + std::to_string(r.since) + ",\"cancelled\":" + (r.cancelled ? "true" : "false") +
        ",\"handed\":" + (r.handed_off ? "true" : "false") + ",\"seed\":" + Quote(Hex(session.secret)) +
        ",\"suffix\":" + Quote(suffix) + ",\"voucher\":" + Quote(voucher) + "}";
  }

  bool Load(std::optional<Reservation>& out) override
  {
    std::error_code ec;
    if (!std::filesystem::exists(cfg.journal, ec))
      return !ec;
    std::ifstream file(cfg.journal, std::ios::binary);
    if (!file)
      return false;
    const std::string data(std::istreambuf_iterator<char>(file), {});
    if (data == "null")
      return true;
    const char* json = data.c_str();
    admission = {Field(json, "profile"), Field(json, "fp"), Field(json, "engine")};
    Reservation r{Listing(json, "seat."), Roster(json, "offer."), admission, Flag(json, "cancelled"),
                  Flag(json, "handed"), Number(json, "since")};
    suffix = Field(json, "suffix");
    voucher = Field(json, "voucher");
    const auto identity = Field(json, "seed") + suffix;
    omc_identity saved{};
    if (identity.size() != 272 || suffix.size() != 208 || r.seat.owner != name ||
        r.seat.declaration != cfg.declaration ||
        omc_identity_from_hex(&saved, identity.c_str(), admission.profile.c_str()))
      return false;
    session = saved.session;
    if (Record(r) != data || !Open(r.seat, true))
      return false;
    chosen = r.offer;
    locked = true;
    registered = true;
    out = std::move(r);
    return true;
  }

  bool Save(const std::optional<Reservation>& r) override
  {
    // The kit retries a failed erase. Keep the crash record until Rooms
    // acknowledges the signed release, including after a lost reply.
    if (!r && !release.empty())
    {
      Drain();
      if (!release.empty())
        return false;
    }
    if (r && suffix.size() != 208)
      return false;
    const std::string bytes = r ? Record(*r) : "null";
    if (omc_save_replace(cfg.journal.c_str(), bytes.data(), bytes.size()))
      return Error("Could not save the pool reservation");
    locked = r.has_value();
    if (!locked)
    {
      chosen.reset();
      committed.clear();
      claimed = false;
    }
    return true;
  }

private:
  bool Error(std::string_view why)
  {
    if (cfg.error)
      cfg.error(why);
    return false;
  }
  void ReleaseLink()
  {
    if (connection && connection->link.done)
      connection->link.done(connection->link.ctx);
    connection.reset();
  }

  YouGame cfg;
  const yg_pool_api* api;
  const std::string name;
  bool registered, failed = false, locked = false, listing = false, pending = false;
  bool claimed = false, recovering = false;
  std::unique_ptr<Member> member;
  OmcKit::Admission admission;
  omc_key session{};
  Entry seat;
  Inbox inbox;
  Set local;
  std::vector<Offer> candidates;
  std::optional<Offer> chosen;
  std::map<std::string, std::string> choices;
  std::optional<Connection> connection;
  Bytes committed;
  std::string suffix, voucher, publication, release, release_body, cursor;
  Signature proof{}, release_sig{};
  int64_t next_list = 0, next_read = 0, next_start = 0, retry_entry = 0, retry_release = 0;
};
#endif
}  // namespace

#if OMC_KIT_YG_POOL
Offer detail::ParseOffer(const char* json)
{
  return Roster(json);
}

// Integration point for an approved, host-owned member. The v1 table and
// poolMember relay only forward requests already signed by a member. Neither
// is a signer capability. A future provider must also bind the manifest to
// the registered declaration, verified profiles, private inbox and go.
#ifdef OMC_KIT_TEST_POOL_HOST
std::optional<YouGame> HostMember();
#else
static std::optional<YouGame> HostMember()
{
  return std::nullopt;
}
#endif
#endif

bool InstallYouGame(DualSearch dual)
{
#if OMC_KIT_YG_POOL
  if (yg_ready() && yg_online_pool())
  {
    const auto* host = yg_online_host();
    if (!host || !host->relay || !host->heard)
      return false;
    if (auto member = HostMember())
      return InstallYouGame(std::move(*member), std::move(dual));
  }
#else
  (void)dual;
#endif
  return false;
}

bool InstallYouGame(YouGame config, DualSearch dual)
{
  if (config.journal.empty())
  {
    const auto root = OmcKit::DataDir();
    if (root.empty())
      return false;
    config.journal = (std::filesystem::path(root) / "pool-seat.json").string();
  }
#if OMC_KIT_YG_POOL
  if (const auto* api = yg_online_pool())
  {
    if (!config.sign || !config.key || !config.describe || !config.receive || !config.send ||
        !config.connect || bool(config.owner_post) != bool(config.owner_result) ||
        config.issuer == PublicBytes{} || (!config.guest && !config.channel.empty()))
      return false;
    static std::unique_ptr<Native> current;
    auto service = std::make_unique<Native>(std::move(config), api);
    if (!Install(*service, std::move(dual)))
      return false;
    current = std::move(service);
    return true;
  }
#else
  (void)dual;
#endif
  // A downgrade must not silently reuse a seat with an uncertain vote.
  std::error_code ec;
  if (!std::filesystem::exists(config.journal, ec))
    return !ec;
  std::ifstream file(config.journal, std::ios::binary);
  return file && std::string(std::istreambuf_iterator<char>(file), {}) == "null";
}
}  // namespace OmcKitPool
