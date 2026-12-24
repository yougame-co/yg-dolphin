// SPDX-License-Identifier: MIT OR Apache-2.0
// The real OMC0 and Archive.cpp from a local Orca tree. The only network here
// is Link() and the two in-memory callbacks for issuer lookup and vote exchange.
#include "Core/Omc/Archive.h"
#include "Core/Omc/OMC0/session.h"
#include <picojson.h>

namespace Archive = Omc::Archive;

static picojson::value Header(std::string_view bytes, std::string_view* body = nullptr)
{
  CHECK(bytes.size() >= 4);
  size_t n = 0;
  for (unsigned char c : bytes.substr(0, 4))
    n = n * 256 + c;
  CHECK(n <= bytes.size() - 4);
  picojson::value header;
  CHECK(picojson::parse(header, std::string(bytes.substr(4, n))).empty());
  if (body)
    *body = bytes.substr(4 + n);
  else
    CHECK(bytes.size() == 4 + n);
  return header;
}

enum class Offer { Share, Veto, Short, Unknown, Zero };

static void Mixed(int kit, Offer offer, uint32_t cutoff = 0)
{
  const int other = !kit;
  const int before = votes;
  omc_key issuer{}, players[2]{};
  omc_identity ids[2]{};
  omc_ticket t{};
  CHECK(!omc_key_new(&issuer));
  uint8_t hash[32];
  omc_sha256(issuer.id, 32, hash);
  std::memcpy(t.key_id, hash, sizeof t.key_id);
  std::strcpy(t.matchmaker, "issuer.test");
  std::strcpy(t.profile, profile);
  std::strcpy(t.mode, OMC_BPP0_1V1);
  t.fingerprint[0] = 42;
  t.n_seats = 2;
  t.not_after = std::time(nullptr) + 3600;
  for (int i : {0, 1})
  {
    CHECK(!omc_key_new(&players[i]) && !omc_identity_new(&ids[i], nullptr));
    CHECK(!omc_seat_sign(&ids[i].seats[0], &players[i], profile, ids[i].session.id, 0, t.not_after));
    ids[i].n_seats = 1;
    t.seats[i].machine = i;
    std::memcpy(t.seats[i].player, players[i].id, 32);
  }
  placement.resize(1024);
  placement.resize(omc_ticket_write(&t, &issuer, placement.data(), placement.size()));
  CHECK(!placement.empty());
  ids[other].ticket = reinterpret_cast<const u8*>(placement.data());
  ids[other].ticket_len = placement.size();
  auto* policy = Match("unranked", true, {.build = "kit"}, MatchSource::Queue, kit, &ids[kit]);
  CHECK(policy);

  Archive::Match match;
  match.host = !other;
  match.public_queue = true;
  match.session = ids[other].session;
  match.mine = Archive::SeatDeclaration("fixture", "unranked", 2, "compatible");
  match.mine->share = offer != Offer::Veto;
  if (offer == Offer::Zero)
    match.mine->digest.fill(0);
  auto token = Archive::Token(*match.mine);
  if (offer == Offer::Short)
    token.pop_back();
  if (offer == Offer::Unknown)
    token.front() = 2;
  const auto link = Link(other);
  uint8_t pad[OMC_BPP0_PAD_BYTES]{};
  omc0_config c{};
  uint32_t last = OMC_BPP0_START_FRAME + OMC_BPP0_EVERY;
#ifdef OMC0_HELLO_TEST_END
  static_assert(OMC0_HELLO_TEST_END == 20);
  c.test_end_frame = cutoff;
#endif
  const int reports = OmcKitFind::receipts;
  c.host = match.host;
  c.secret = pad;
  c.secret_len = 16; // same synthetic bytes as Ticket()
  c.build = "fixture";
  c.profile = profile;
  c.me = &ids[other];
  c.unix_time = std::time(nullptr);
  c.input_bytes = sizeof pad;
  c.hash_every = OMC_BPP0_EVERY;
  c.first_frame = OMC_BPP0_START_FRAME;
  c.frame_us = 16683;
  c.timesync2 = c.suggest = 1;
  c.ctx = link.ctx;
  c.send = link.send;
  c.token = token.data();
  c.token_len = token.size();
  auto* peer = omc0_session_new(&c);
  CHECK(peer && !omc0_offer_mode(peer, t.mode, t.fingerprint));
  bool playing = false;
  omc_archive expected{};
  for (int step = 0; step < 500; ++step)
  {
    now += c.frame_us;
    omc_drv_frame(made, pad);
    while (!inbox[other].empty())
    {
      const auto& packet = inbox[other].front();
      omc0_receive(peer, packet.data(), packet.size(), now);
      inbox[other].pop_front();
    }
    if (playing)
      omc0_add_input(peer, other, pad);
    int n = 0;
    for (auto* e = omc0_update(peer, now, &n); n--; ++e)
    {
      switch (e->type)
      {
      case OMC0_CONNECTED:
      {
        omc0_peer_info info{};
        CHECK(!omc0_peer(peer, &info));
#ifdef OMC0_HELLO_TEST_END
        if (cutoff)
        {
          CHECK(info.test_end_frame == OMC_BPP0_START_FRAME + 17);
          if (info.test_end_frame == cutoff)
            last = cutoff;
        }
#endif
        match.theirs = Archive::FromToken({info.token, info.token_len});
        CHECK(match.theirs && match.theirs->share);
        const uint8_t picks[] = {1, 1};
        CHECK(!omc0_propose(peer, picks, sizeof picks));
        break;
      }
      case OMC0_PROPOSAL:
        if (match.host)
          CHECK(!omc0_setup(peer, setup.data(), setup.size(), 1, 2));
        break;
      case OMC0_SETUP:
        if (!match.host)
          break;
        CHECK(!omc0_barrier(peer, e->data, e->len));
        [[fallthrough]];
      case OMC0_BARRIER:
        CHECK(!omc0_ready(peer, 0));
        break;
      case OMC0_START:
        expected = *policy;
        playing = true;
        break;
      case OMC0_ADVANCE:
        if (e->frame % c.hash_every == 0)
          omc0_add_hash(peer, e->frame, 0);
        if (e->frame == last)
        {
          omc_result result{};
          result.final_frame = e->frame;
          result.n_ports = 2;
          result.ports[0].placement = result.ports[1].port = 1;
          result.ports[1].placement = 2;
          CHECK(!omc0_finish(peer, &result));
        }
        break;
      case OMC0_RESULT:
        match.verified = true;
        playing = false;
        break;
      default:
        break;
      }
    }
  }
  CHECK(match.verified);
  omc0_stats stats{};
  omc0_get_stats(peer, &stats);
  CHECK(stats.checks_equal == (last - c.first_frame) / c.hash_every + 1);
  CHECK(stats.confirmed > last && stats.frame == last + 1);
  CHECK(!detail::MatchEnd().ResumeQueue());
  size_t len = 0;
  const auto* bytes = static_cast<const u8*>(omc0_session_receipt(peer, &len));
  CHECK(bytes && len);
  match.receipt.assign(bytes, bytes + len);
  match.record = Archive::Snapshot(omc0_session_record(peer));
  omc0_session_free(peer);
  Detach();
  if (cutoff && last == cutoff)
  {
    CHECK(reports == OmcKitFind::receipts && votes == before);
    CheckJournal(false, true);
    return;
  }
  CHECK(OmcKitFind::receipts == reports + 1);
  CHECK(OmcKitFind::received.size() == len && !std::memcmp(match.receipt.data(), OmcKitFind::received.data(), len));
  const bool share = offer == Offer::Share;
  CHECK(votes == before + share);
  CheckJournal(share);
  if (!share)
    return;
  CHECK(!std::memcmp(expected.declarations[kit], match.theirs->digest.data(), 32));
  CHECK(!std::memcmp(expected.declarations[other], match.mine->digest.data(), 32));
  CHECK(std::memcmp(expected.declarations[0], expected.declarations[1], 32));

  const auto first = Header(vote);
  const auto& sig = first.get("signatures").get<picojson::array>();
  CHECK(sig[kit].is<std::string>() && sig[other].is<picojson::null>());
  Archive::Transport site;
  site.now = [] { return std::time(nullptr); };
  site.wait = [](auto) { CHECK(false); };
  site.get = [&](const std::string&) {
    return R"({"replays":"https://issuer.test/replays","pools":[{"major":0,"minor":4}],"keys":[{"id":")" +
           Hex(hash, 8) + R"(","key":")" + Hex(issuer.id, 32) + R"("}]})";
  };
  int uploads = 0;
  site.post = [&](const std::string& url, std::span<const u8> data, std::string* reply) {
    std::string_view body;
    const auto header = Header({reinterpret_cast<const char*>(data.data()), data.size()}, &body);
    CHECK(header.get("manifest") == first.get("manifest"));
    const auto& pair = header.get("signatures").get<picojson::array>();
    if (url.ends_with("/votes"))
    {
      CHECK(body.empty() && pair[kit].is<picojson::null>() && pair[other].is<std::string>());
      *reply = sig[kit].get<std::string>();
      return 200;
    }
    CHECK(body == file);
    uint8_t signatures[2][64];
    for (int i : {0, 1})
    {
      const auto& hex = pair[i].get<std::string>();
      CHECK(hex.size() == 128);
      for (size_t j = 0; j < 64; ++j)
        signatures[i][j] = static_cast<uint8_t>(std::stoul(hex.substr(2 * j, 2), nullptr, 16));
    }
    CHECK(!omc_archive_verify(&expected, match.receipt.data(), len,
                              reinterpret_cast<const u8*>(body.data()), body.size(), signatures));
    ++uploads;
    return 201;
  };
  CHECK(Archive::Publish(match, site).outcome == Archive::Outcome::Archived);
  CHECK(uploads == 1);
}

int main(int argc, char** argv)
{
  profile = OMC_BPP0_PROFILE;
  omc_bpp0_setup game{};
  game.ports[1].character = 5;
  game.ports[2].state = game.ports[3].state = 3;
  game.countdown_pad[2][0x38] = game.countdown_pad[3][0x38] = 0xff;
  omc_bpp0_rules(&game);
  setup.resize(OMC_BPP0_MAX_SETUP);
  setup.resize(omc_bpp0_setup_encode(&game, setup.data(), setup.size()));
  CHECK(!omc_bpp0_check(OMC_BPP0_1V1, setup.data(), setup.size(), nullptr, 0, 3));
#ifdef OMC0_HELLO_TEST_END
  if (argc == 2 && !std::strcmp(argv[1], "--test-end"))
  {
    Mixed(0, Offer::Share, OMC_BPP0_START_FRAME + 17);
    Mixed(1, Offer::Share, OMC_BPP0_START_FRAME + 17);
    Mixed(0, Offer::Share, OMC_BPP0_START_FRAME + 18);  // unequal
    Mixed(1, Offer::Share);  // kit alone
    return 0;
  }
#endif
  Mixed(0, Offer::Share);
  Mixed(1, Offer::Share);
  for (auto offer : {Offer::Veto, Offer::Short, Offer::Unknown, Offer::Zero})
    Mixed(0, offer);
}
