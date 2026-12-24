// Shared P+ profile, synthetic guest RAM and the driver's agreed input rows.
// SPDX-License-Identifier: GPL-2.0-or-later
#undef omc_drv_new  // the kit's calls come here as pause_driver
#include "queue_pair.h"
#include "OmcKitEvents.h"
#include "omc/brawl_pplus0.h"
#include "../../src/session_internal.h"
#include <array>
#include <memory>

using namespace OmcKit;
static omc_drv_status status;
extern "C" void pause_status(const omc_drv*, omc_drv_status* out) { *out = status; }
// The kit's own driver runs here, frame by frame, not on its poller.
extern "C" void manual_poll(omc_drv*) {}
static omc_drv* made;
static omc_drv_host callbacks;
extern "C" omc_drv* pause_driver(const omc_drv_config* config, const omc_drv_host* host, const char** why)
{
  callbacks = *host;
  return made = omc_drv_new(config, host, why);
}

static int bad;
static void Want(const std::string& what, bool ok)
{
  std::fprintf(stderr, "%s: %s\n", ok ? "ok  " : "FAIL", what.c_str()), bad += !ok;
}

// Real OMC0 HELLOs over memory links. Old peers omit the new bit.
enum PeerBuild { Old, New, BO };

static void Connect(PeerBuild host, PeerBuild guest, int local, bool queue = true)
{
  const PeerBuild builds[]{host, guest};
  omc_link links[]{Link(0), Link(1)};
  omc_session* sessions[2]{};
  uint8_t fp[32]{}, shared[16]{};
  for (int i : {0, 1})
  {
    packets[i].clear();
    omc_config c{};
    c.struct_size = sizeof c;
    c.host = !i;
    c.profile = OMC_BPP0_PROFILE;
    c.build = builds[i] == BO ? "BO 0.2.64" : "Dolphin";
    c.secret = shared;
    c.secret_len = sizeof shared;
    c.engine_release = "fixture";
    c.input_bytes = OMC_BPP0_PAD_BYTES;
    c.first_frame = OMC_BPP0_START_FRAME;
    c.frame_us = 16683;
    c.hash_every = OMC_BPP0_EVERY;
    c.send = links[i].send;
    c.ctx = links[i].ctx;
    sessions[i] = omc_session_new(&c);
    CHECK(sessions[i] && !omc_offer_mode(sessions[i], status.peer.mode, fp));
    if (builds[i] == New)
      profile->OfferFeatures(sessions[i]);
    if (queue && builds[i] == New)
      profile->OfferQueueFeatures(sessions[i]);
    if (builds[i] != Old || i == 0)
      omc_session_offer_suggestions(sessions[i]);  // bit 0 must coexist with bit 2
  }
  for (int round = 0; round < 4; ++round)
    for (int i : {0, 1})
    {
      int n;
      if (round)
        omc_link_poll(&links[i], sessions[i], 0);
      omc_update(sessions[i], omc_now_us(), &n);
    }
  for (auto* session : sessions)
  {
    omc_peer_info peer{};
    CHECK(!omc_peer(session, &peer));
    CHECK(bool(omc_no_pause(session)) == (queue && host == New && guest == New));
    CHECK(bool(omc_stage_hazards(session)) == (host == New && guest == New));  // a queue or not
  }
  profile->Connected(sessions[local], queue);
  for (auto* session : sessions)
    omc_session_free(session);
}

static void Press(const Guest& g, bool suppressed)
{
  constexpr uint32_t slots = 0x805BAD00, pads = 0x80020000, flags = 0x8001011B;
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> inputs{};
  for (int port : {0, 1})
  {
    auto* pad = inputs.data() + port * OMC_BPP0_PAD_BYTES;
    for (int duration : {1, 60})
    {
      profile->Saved(120);
      for (bool rollback : {false, true})
      {
        if (rollback)
          profile->Restored(120);
        for (int i = 0; i <= duration; ++i)
        {
          const uint8_t down = i < duration ? 0x14 : 0x04;  // Start + X, then X
          for (int word = 0; word < 6; ++word)
            pad[4 * word + 2] = down;
          g.Set32(0x80584084, 2);
          for (int j = 0; j < 4; ++j)
            g.Set32(0x80584080 + 8 * j, 0);
          for (int off = 0x44; off < 0x944; off += 0x40)
            for (int word = 0; word < 6; ++word)
              g.Set32(pads + off + 4 * word, 0x1100);
          profile->SetInputs(g, 120 + i, inputs.data(), rollback);
          CHECK(pad[2] == down && !g.U8(flags));
          for (int word = 0; word < 6; ++word)
            CHECK(g.U32(slots + port * 0x40 + 4 * word) == (suppressed ? 0x400u : uint32_t(down) << 8));
          CHECK(g.U32(0x80584084) == (suppressed ? 0 : 2));
          for (int j = 0; j < 4; ++j)
            CHECK(g.U32(0x80584080 + 8 * j) == (suppressed ? 50 : 0));
          for (int off = 0x44; off < 0x944; off += 0x40)
            for (int word = 0; word < 6; ++word)
              CHECK(g.U32(pads + off + 4 * word) == (suppressed ? 0x100 : 0x1100));
        }
      }
    }
    inputs.fill(0);
  }
}

// A recorded match with a tap and a 60-frame hold of Start from each side, played back.
static void PlayBack(const Guest& g, const uint8_t* setup, size_t len, const char* rule, const char* mode,
                     const char* contract, bool suppressed)
{
  constexpr uint32_t slots = 0x805BAD00, first = OMC_BPP0_START_FRAME, frames = 160;
  constexpr uint8_t ports[] = {0, 1};
  const auto start = [](uint32_t i) {  // port 0: a tap, then a hold. Port 1 the same, later
    return i == 5 || (i >= 10 && i < 70) ? 1 : i == 75 || (i >= 80 && i < 140) ? 2 : 0;
  };
  omc_record* made = omc_record_new();
  omc_record_set(made, "contract", contract), omc_record_set(made, "mode", mode);
  if (rule)
    omc_record_set(made, "no_pause", rule);
  omc_record_set_setup(made, setup, len);
  CHECK(!omc_record_input_format(made, first, ports, 2, OMC_BPP0_PAD_BYTES));
  for (uint32_t i = 0; i < frames; ++i)
  {
    std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> row{};
    for (int port : {0, 1})
      row[port * OMC_BPP0_PAD_BYTES + 2] = start(i) == port + 1 ? 0x14 : 0x04;  // X, with Start or without
    CHECK(!omc_record_add_input(made, first + i, row.data()));
  }
  uint8_t* bytes = nullptr;
  size_t size = 0;
  CHECK(!omc_record_save(made, &bytes, &size));
  omc_record* record = omc_record_load(bytes, size);
  omc_free(bytes), omc_record_free(made);
  CHECK(record);

  status.ports = 3;  // a replay plays both
  profile->Recorded(*record);
  CHECK(!profile->Load(setup, len) && !profile->Start(setup, len));
  omc_result result{};
  for (uint32_t i = 0; i < frames; ++i)
  {
    g.Set32(0x80584084, 2);
    profile->SetInputs(g, first + i, omc_record_input(record, first + i), false);
    for (int port : {0, 1})
      CHECK(g.U32(slots + port * 0x40) == (start(i) == port + 1 && !suppressed ? 0x1400u : 0x400u));
    CHECK(g.U32(0x80584084) == (suppressed ? 0 : 2) && !g.U8(0x8001011B));
    CHECK(!profile->Over(first + i, &result));
  }
  profile->Ended("result");  // a live match next must not inherit the replay's rule
  Want(std::string("a replay with no_pause ") + (rule ? rule : "absent") + " ends with P+'s words " +
           (suppressed ? "cleared" : "as they were"),
       g.U32(0x80584084) == (suppressed ? 0 : 2) && (!suppressed || !g.U32(0x80584080)));
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> tap{};
  tap[2] = 0x10;
  status.ports = 1;
  CHECK(!profile->Load(setup, len) && !profile->Start(setup, len));
  profile->SetInputs(g, first, tap.data(), false);
  CHECK(g.U32(slots) == 0x1000);
  omc_record_free(record);
}

// P+'s pause word, then its four hold timers.
using PauseWords = std::array<uint32_t, 5>;
constexpr uint32_t pause_words[] = {0x80584084, 0x80584080, 0x80584088, 0x80584090, 0x80584098};
static void Put(const Guest& g, const PauseWords& words)
{
  for (size_t i = 0; i < words.size(); ++i)
    g.Set32(pause_words[i], words[i]);
}
static bool Has(const Guest& g, const PauseWords& words)
{
  for (size_t i = 0; i < words.size(); ++i)
    if (g.U32(pause_words[i]) != words[i])
      return false;
  return true;
}

// P+'s "Allow Pausing When Set to Off" at a match's start: 2 for its hold, else the rule (1, a tap).
static void MatchStarts(const Guest& g, uint32_t rule)
{
  g.Set32(pause_words[0], rule ? rule : 2);
}

// Its "Hold Start to Pause" on every pad read, menus included. Frames until a held Start gets through.
static int GameSeesStart(const Guest& g)
{
  for (int frame = 1; frame <= 60; ++frame)
  {
    const uint32_t timer = g.U32(pause_words[1]);
    if (g.U32(pause_words[0]) != 2 || timer >= 50)
      return frame;
    g.Set32(pause_words[1], timer + 1);
  }
  return 0;
}

// The same hold, as profile->LocalPads follows it. Frames until Start is sent.
static int TapsUntilStart(const Guest& g)
{
  GCPadStatus pad{};
  pad.isConnected = true;
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> sent{};
  Pad(0, &pad);
  CHECK(profile->LocalPads(g, sent.data(), sent.size()));  // let go first
  pad.button = 0x1000;
  Pad(0, &pad);
  for (int frame = 1; frame <= 60; ++frame)
  {
    CHECK(profile->LocalPads(g, sent.data(), sent.size()));
    if (sent[2] & 0x10)
      return frame;
  }
  return 0;
}

// However a match with the rule ends, P+ finds its words as after its own win and loss codes.
static void LeavesNothing(const Guest& g)
{
  constexpr PauseWords ruled{0, 50, 50, 50, 50}, clean{};
  constexpr uint32_t flags = 0x8001011B, game_set = 0x80012074;
  g.Set32(0x80002054, 0x80012000);  // the result screen's task, as in the KO cases
  g.Set32(0x805A00E0, 0x80013000);
  g.Set32(0x80013008, 0x80014000);
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> idle{}, quit{};
  quit[2] = 0x11, quit[3] = 0x60;
  omc_result result{};
  const auto run = [&](uint32_t frame, bool chord, bool ko, bool again) {
    profile->SetInputs(g, frame, chord ? quit.data() : idle.data(), again);
    g.Set8(game_set, ko);
    return profile->Over(frame, &result);
  };
  enum Kind { KO, Quit, Lost };
  const std::pair<Kind, const char*> ends[] = {{KO, "result"}, {Quit, "left:quit"}, {Lost, "left:timeout"},
                                               {Lost, "void_all"}, {Lost, "desync"}, {Lost, ""}};
  for (const auto& [kind, how] : ends)
    for (int rollback = 0; rollback < 4; ++rollback)
    {
      const auto name = std::string("end \"") + how + "\", rollback " + std::to_string(rollback);
      Put(g, {2, 7, 0, 3, 49});
      Connect(New, New, 0);
      run(120, false, false, false);
      bool kept = Has(g, ruled);
      run(121, kind == Quit, kind == KO, false);
      kept &= Has(g, ruled);
      if (rollback)
      {
        // Back across the end: to a state from before it, or from before the rule's first frame. The
        // game's ending may be undone, so nothing may be written until the session itself has closed.
        g.Set8(flags, 0), g.Set8(game_set, 0);
        if (rollback == 2)
          Put(g, {2, 7, 0, 3, 49});
        profile->Restored(rollback == 2 ? 120 : 121);
        kept &= rollback == 2 || Has(g, ruled);
        if (rollback == 2)
          run(120, false, false, true), kept &= Has(g, ruled);
        if (rollback < 3)
          run(121, kind == Quit, kind == KO, true), kept &= Has(g, ruled);
      }
      run(122, false, kind == KO, false);
      kept &= Has(g, ruled);
      Want(name + ": the rule holds until the session closes", kept);
      profile->Ended(how);
      Want(name + ": word and timers 0 after it", Has(g, clean));
      g.Set8(flags, 0), g.Set8(game_set, 0);

      Want(name + ": a press of Start works in the menus", GameSeesStart(g) == 1);
      constexpr PauseWords later{2, 5, 6, 7, 8};
      Put(g, later);
      profile->Ended(how);
      Want(name + ": written once", Has(g, later));
      Put(g, clean);

      for (uint32_t rule : {0u, 1u})  // then a friend's match, hold and normal pause
      {
        Connect(New, New, 0, false);
        MatchStarts(g, rule);
        Want(name + (rule ? ": a friend's match pauses on a press" : ": a friend's match holds Start 50 frames"),
             GameSeesStart(g) == (rule ? 1 : 51) && TapsUntilStart(g) == (rule ? 1 : 50));
        run(120, false, false, false);
        profile->Ended("result");
        Want(name + ": a friend's match keeps P+'s word", g.U32(pause_words[0]) == (rule ? 1u : 2u));
        Put(g, clean);
      }
    }
  g.Set32(0x80002054, 0);
  g.Set32(0x805A00E0, 0);
}

// The online library can turn a queue search into a friend's room. Only the ticket says so.
static void TicketDecides(const char* mode, bool queue)
{
  Connect(New, New, 0, !queue);  // the other answer first
  CHECK(!std::strcmp(profile->PauseRule(), queue ? "0" : "1"));
  packets[0].clear(), packets[1].clear();
  omc_drv_config c{};
  c.size = sizeof c;
  profile->Configure(&c);
  c.build = "BO 0.2.64";  // its rule goes by name, so our own answer matters too
  omc_drv_host h{};
  h.size = sizeof h;
  h.picks = [](void*, uint8_t*, size_t) -> size_t { return 0; };
  h.load = h.start = [](void*, const uint8_t*, size_t) { return 0; };
  h.hash = [](void*) -> uint64_t { return 0; };
  h.run = [](void*, uint32_t, const uint8_t*, int) {};
  h.over = [](void*, uint32_t, omc_result*) { return 0; };
  auto* peer = omc_drv_new(&c, &h, nullptr);
  const auto theirs = Link(1), ours = Link(0);
  const auto ticket = [&](int side) { return Ticket(side) + "OMC_MODE=" + mode + "\n"; };
  CHECK(peer && !omc_drv_link(peer, &theirs) && !omc_drv_ticket(peer, ticket(1).data(), ticket(1).size()));
  CHECK(!omc_offer_no_pause(omc_drv_session(peer)));
  const auto text = ticket(0);
  CHECK(Matched(text.data(), text.size(), &ours, nullptr, {}, MatchSource::Queue));
  omc_peer_info info{};
  const auto met = [&] {
    return !omc_peer(omc_drv_session(peer), &info) && !omc_peer(omc_drv_session(made), &info);
  };
  const auto run = [&] {
    omc_drv_frame(made, nullptr), omc_drv_frame(peer, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  };
  for (int i = 0; i < 3000 && !met(); ++i)
    run();
  CHECK(met());
  const std::string name = std::string("a queue search's \"") + mode + "\" ticket ";
  Want(name + (queue ? "offers the rule" : "offers no rule"), bool(omc_no_pause(omc_drv_session(peer))) == queue);
  Want(name + (queue ? "uses it" : "pauses as a friend's match"),
       !std::strcmp(profile->PauseRule(), queue ? "1" : "0"));
  Want(name + (queue ? "counts as the queue's" : "doesn't count as the queue's"),
       OmcKit::detail::MatchEnd().from_queue == queue);
  Leave();
  for (int i = 0; i < 10; ++i)
    run();
  omc_drv_free(peer);
}

// Both sides name the player who pressed, whichever game closed first ("You left the match" is the
// driver's line for that one, "left:quit" the other's).
static void WhoLeft(const Guest& g, const uint8_t* setup, size_t len)
{
  constexpr uint32_t flags = 0x8001011B;
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> row{};
  omc_result result{};
  const auto start = [&](int local, bool rule) {
    status.ports = 1 << local;
    CHECK(!profile->Load(setup, len) && !profile->Start(setup, len));
    Connect(New, New, local, rule);
    for (const char* what : {"meeting", "playing"})
      callbacks.note(callbacks.ctx, what, "");
    OmcKit::detail::FollowQueueLink();
  };
  const auto run = [&](uint32_t frame, int pressed, bool quit, bool again) {
    for (int port : {0, 1})
      row[port * OMC_BPP0_PAD_BYTES + 2] = pressed >> port & 1 ? 0x11 : 0,
      row[port * OMC_BPP0_PAD_BYTES + 3] = pressed >> port & 1 ? 0x60 : 0;
    g.Set8(flags, 0);
    profile->SetInputs(g, frame, row.data(), again);
    if (quit)
      g.Set8(flags, 0x30);  // as the game's own pause screen does
    CHECK(!profile->Over(frame, &result));
  };
  const auto end = [&](const char* how) {
    callbacks.note(callbacks.ctx, "over", how);
    g.Set8(flags, 0);
    return OmcKit::detail::MatchEnd();
  };
  const std::string mine = "You left the match", theirs = "The other player left the match";
  for (bool rule : {true, false})
    for (int local : {0, 1})
      for (int pressed : {1, 2, 3, 0})
        for (const char* how : {"You left the match", "left:quit"})
        {
          start(local, rule);
          run(200, 0, false, false);
          run(201, pressed == 3 ? 1 : pressed, true, false);
          run(202, 0, true, false);
          profile->Restored(201);
          run(201, pressed, true, true);  // the second player's press can come late
          run(202, 0, true, true);
          const bool first = !std::strcmp(how, "You left the match"), here = pressed >> local & 1;
          if (first)
            profile->kit->Leave("Match over: a player quit");  // our own game closed first
          const auto over = end(how);
          const auto name = std::string(rule ? "no pause" : "pause screen") + ", port " + std::to_string(local) +
                            ", pressed " + std::to_string(pressed) + ", " + how;
          Want(name + ": " + over.outcome.text, over.outcome.text == (here    ? mine :
                                                                     pressed ? theirs :
                                                                               "Match over: a player quit"));
          const bool again = !here && (pressed || !first);
          Want(name + (again ? ": searches again" : ": out of the queue"), over.ResumeQueue() == again);
          if (again && pressed)
            Want(name + ": says so", over.RetryNotice().text == theirs);
        }
  // They quit, our game closed first, and still no new search.
  for (const char* why : {"a friend's match", "a result", "cancelled first", "cancelled after"})
  {
    const std::string_view how = why;
    start(0, true);
    if (how == "a friend's match")
      callbacks.note(callbacks.ctx, "meeting", ""), callbacks.note(callbacks.ctx, "playing", "");
    run(201, 2, true, false);
    if (how == "cancelled first")
      OmcKit::Leave();
    profile->kit->Leave("Match over: a player quit");
    if (how == "a result")
    {
      std::any none;
      OmcKit::detail::QuitBy(profile->WhoQuit());
      OmcKit::detail::DriverNote("over", mine, false, {}, none, "", OMC_END_RESULT);
      g.Set8(flags, 0);
    }
    else
      end(mine.c_str());
    if (how == "cancelled after")
      OmcKit::Leave();
    Want(std::string("they quit, no new search: ") + why, !OmcKit::detail::MatchEnd().ResumeQueue());
  }
  // The last match's quit says nothing about leaving the next one before it starts.
  start(0, true);
  run(201, 2, true, false);
  CHECK(end("left:quit").outcome.text == theirs);
  Connect(New, New, 0);
  callbacks.note(callbacks.ctx, "meeting", "");
  Want("leaving the next match early", end("You left the match").outcome.text == mine);
  // Our buttons went out, and the other side left on them before our own game ran that frame.
  for (bool pressed : {true, false})
  {
    start(0, true);
    GCPadStatus pad{};
    pad.isConnected = true;
    pad.button = pressed ? 0x1160 : 0x1000;
    Pad(0, &pad);
    CHECK(profile->LocalPads(g, row.data(), row.size()));
    pad.button = 0;
    Pad(0, &pad);
    CHECK(profile->LocalPads(g, row.data(), row.size()));
    Want(pressed ? "quit buttons sent, not yet run" : "no quit buttons sent",
         end("left:quit").outcome.text == (pressed ? mine : theirs));
  }
  // The same while the link stalls: the pads are read every 500 us and no frame is played. The press
  // counts for 30 new frames, however often the pads are read or a rollback runs old frames again.
  const auto waits = [&](bool pressed, int frames, int reruns, const char* how = "left:quit") {
    start(0, true);
    GCPadStatus pad{};
    pad.isConnected = true;
    pad.button = pressed ? 0x1160 : 0;
    Pad(0, &pad);
    CHECK(profile->LocalPads(g, row.data(), row.size()));
    pad.button = 0;
    Pad(0, &pad);
    const auto stall = [&] {
      std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> sent{};
      for (int i = 0; i < 100; ++i)
        CHECK(profile->LocalPads(g, sent.data(), sent.size()));
    };
    stall();
    for (int i = 0; i < frames; ++i)
      run(200 + i, 0, false, false);
    for (int i = 0; i < reruns; ++i)
      run(200 + i, 0, false, true);
    stall();
    return end(how);
  };
  for (const auto& [frames, reruns] : {std::pair{0, 0}, {29, 0}, {29, 29}, {30, 0}})
  {
    const auto over = waits(true, frames, reruns);
    const bool here = frames < 30;
    const auto name = "quit buttons sent, then a stall, " + std::to_string(frames) + " frames played, " +
                      std::to_string(reruns) + " run again";
    Want(name + ": " + over.outcome.text, over.outcome.text == (here ? mine : theirs));
    Want(name + (here ? ": out of the queue" : ": searches again"), over.ResumeQueue() != here);
  }
  const auto stayed = waits(false, 0, 0);
  Want("they quit during a stall: " + stayed.outcome.text, stayed.outcome.text == theirs);
  Want("they quit during a stall: searches again", stayed.ResumeQueue());
  // The other side goes silent, a player quits, and then the wait runs out. The text still says the
  // connection was lost, but whoever pressed quit is not searched again. Nobody else loses the search.
  for (const char* how : {"left:timeout", "void_all", "desync"})
    for (int pressed : {0, 1, 2, 3})
    {
      start(0, true);
      run(200, 0, false, false);
      const auto plain = end(how);  // the same end with no quit
      start(0, true);
      run(201, pressed, pressed != 0, false);
      const auto over = end(how);
      const bool here = pressed & 1;
      const auto name = std::string("pressed ") + std::to_string(pressed) + ", then " + how;
      Want(name + ": " + over.outcome.text,
           over.outcome.text == plain.outcome.text && over.outcome.reason == plain.outcome.reason);
      Want(name + (here ? ": out of the queue" : ": searches again"), plain.ResumeQueue() && over.ResumeQueue() != here);
      Want(name + ": the menu's wait goes with the search", over.waiting_for_menu != here);
    }
  // The same for a press inside the stall itself, let go before a frame ran.
  for (bool pressed : {true, false})
  {
    const auto over = waits(pressed, 0, 0, "left:timeout");
    Want(std::string(pressed ? "quit" : "no quit") + " inside a stall, then left:timeout: " + over.outcome.text,
         over.outcome.text == omc_left_text("timeout"));
    Want(std::string(pressed ? "quit" : "no quit") + " inside a stall, then left:timeout: the search",
         over.ResumeQueue() != pressed);
  }
  // A quit a rollback took back is no quit.
  start(0, true);
  run(201, 1, true, false);
  profile->Restored(201);
  run(201, 0, false, true);
  Want("a quit taken back, then left:timeout: searches again", end("left:timeout").ResumeQueue());
  // Nor does the last match's quit keep a player out when the next opponent never gets through.
  start(0, true);
  run(201, 1, true, false);
  CHECK(!end("left:timeout").ResumeQueue());
  callbacks.note(callbacks.ctx, "meeting", "");
  OmcKit::detail::FollowQueueLink();
  Want("the last match's quit, then a silent new opponent: searches again", end("left:timeout").ResumeQueue());
  // A quit a rollback took back, and ends that are not a quit, keep their own words.
  for (const char* how : {"left:timeout", "Match over", "You left the match"})
  {
    start(0, true);
    run(201, 2, true, false);
    if (std::string_view(how) == mine)
      profile->Restored(201), run(201, 0, false, true);
    Want(std::string("not a quit: ") + how,
         end(how).outcome.text == (std::strncmp(how, "left:", 5) ? how : omc_left_text(how + 5)));
  }
}

int main()
{
  SConfig::GetInstance().game_id = "RSBE01";
  auto& system = Core::System::GetInstance();
  system.ram.resize(0xc00000);
  system.exram.resize(0x200000);
  status.state = "idle";
  CHECK(Attach({}));
  PatchHooks(system);
  const auto& g = *profile->guest;
  status.state = "playing";
  status.peer.mode = OMC_BPP0_1V1;
  status.ports = 1;
  auto setup = std::make_unique<omc_bpp0_setup>();
  setup->ports[0].character = 3;
  setup->ports[1].character = 5;
  setup->ports[2].state = setup->ports[3].state = 3;
  setup->countdown_pad[2][0x38] = setup->countdown_pad[3][0x38] = 0xFF;
  setup->init_block[0x13] = 1;
  omc_bpp0_rules(setup.get());
  CHECK(setup->set_rule[0x0a] == 1);
  uint8_t bytes[OMC_BPP0_MAX_SETUP];
  const auto len = omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes);
  CHECK(len && !omc_bpp0_check(status.peer.mode, bytes, len, nullptr, 0, 3));
  CHECK(!profile->Load(bytes, len) && !profile->Start(bytes, len));

  constexpr uint32_t slots = 0x805BAD00, pads = 0x80020000, flags = 0x8001011B;
  g.Set32(0x805A0040, pads);
  g.Set32(0x805A0060, 0x80001000);
  g.Set32(0x80001004, 0x80002000);
  g.Set32(0x80002000, 0x80003000);
  g.Set32(0x80002068, 0x80010000);
  g.Set32(0x80010000, 0x80011000);
  CHECK(g.Write(0x80003000, "scMelee", sizeof "scMelee"));
  CHECK(g.Write(0x80011000, "StOperatorInfoMelee", sizeof "StOperatorInfoMelee"));

  for (int local : {0, 1})
  {
    Connect(New, New, local);
    CHECK(!std::strcmp(profile->PauseRule(), "1"));
    Press(g, true);
    Connect(New, Old, local);
    Press(g, false);
    Connect(Old, New, local);
    Press(g, false);
    Connect(Old, Old, local);
    Press(g, false);
    Connect(local ? BO : New, local ? New : BO, local);
    Press(g, true);
    // Same BO build and same plain 1v1. A private room uses ordinary Versus.
    Connect(local ? BO : New, local ? New : BO, local, false);
    Press(g, false);
    Connect(New, New, local, false);
    CHECK(!std::strcmp(profile->PauseRule(), "0"));
    Press(g, false);
  }
  Connect(New, New, 0);
  std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> inputs{};
  omc_result result{};
  for (int port : {0, 1})
  {
    auto* pad = inputs.data() + port * OMC_BPP0_PAD_BYTES;
    // A prediction may add a quit or miss one. Only this frame's row decides.
    for (int type = 0; type < 4; ++type)
    {
      constexpr uint32_t masks[] = {0x1160, 0x1160, 0x1340, 0x11210};
      const uint32_t mask = masks[type];
      inputs.fill(0);
      pad[0x3F] = type;
      pad[1] = mask >> 16;
      pad[2] = mask >> 8;
      pad[3] = mask;
      profile->Saved(200);
      profile->SetInputs(g, 200, inputs.data(), false);
      CHECK(g.U8(flags) == 0x30 && !profile->Over(200, &result) && !profile->Hash());
      CHECK(!(g.U32(slots + (port + (type ? 4 : 0)) * 0x40) & 0x1000));
      g.Set8(flags, 0);  // guest restore
      profile->Restored(200);
      pad[2] &= ~0x10;
      profile->SetInputs(g, 200, inputs.data(), true);
      CHECK(!g.U8(flags) && !profile->Over(200, &result) && profile->Hash());
      profile->Restored(200);
      pad[2] |= 0x10;
      profile->SetInputs(g, 200, inputs.data(), true);
      CHECK(g.U8(flags) == 0x30 && !profile->Over(200, &result));
      g.Set8(flags, 0);
    }
    inputs.fill(0);
  }

  // A KO and a quit on one frame: the KO counts, as in Brawl Online and Orca.
  {
    const auto run = [&](uint32_t frame, bool chord, bool ko) {
      std::array<uint8_t, 2 * OMC_BPP0_PAD_BYTES> row{};
      if (chord)
        row[2] = 0x11, row[3] = 0x60;
      profile->SetInputs(g, frame, row.data(), true);
      g.Set8(0x80012074, ko);
      result = {};
      return profile->Over(frame, &result);
    };
    const auto back = [&](uint32_t frame) { g.Set8(flags, 0); g.Set8(0x80012074, 0); profile->Restored(frame); };
    int bad = 0;
    const auto want = [&](const char* what, bool ok) {
      std::fprintf(stderr, "%s: %s\n", ok ? "ok  " : "FAIL", what), bad += !ok;
    };
    g.Set32(0x80002054, 0x80012000);
    g.Set32(0x805A00E0, 0x80013000);  // the game globals the L1 read goes through
    g.Set32(0x80013008, 0x80014000);
    // Frames only ever rerun in order, so start each case from one before every earlier end.
    const auto fresh = [&] { back(190); CHECK(run(190, false, false) == 0); };
    fresh();
    want("KO alone saves", run(300, false, true) == 1 && profile->Hash());
    back(300);
    want("KO and quit on one frame saves the KO", run(300, true, true) == 1 && result.n_ports == 2);
    want("its final hash is the real one", profile->Hash() != 0);
    back(300);
    want("rollback removes the KO: a quit", run(300, true, false) == 0 && !profile->Hash());
    back(300);
    want("rollback puts the KO back: saved", run(300, true, true) == 1 && profile->Hash());
    back(299);
    want("late input moves the quit one frame earlier: no result",
         run(299, true, false) == 0 && run(300, false, true) == 0 && run(301, false, true) == 0);
    back(300);
    g.Set8(flags, 0x30);  // the state saved after frame 299 holds the quit
    want("rerun of only the KO frame keeps the earlier quit", run(300, false, true) == 0);
    back(299);
    want("rollback removes the earlier quit: the KO saves",
         run(299, false, false) == 0 && run(300, false, true) == 1 && profile->Hash());
    // The last KO, then the chord on that frame and later ones, with a rollback across it.
    for (uint32_t later : {0u, 1u, 10u, 60u})
    {
      fresh();
      const auto name = "KO at 400, chord " + std::to_string(later) + " frames later";
      for (bool again : {false, true})
      {
        back(399);
        bool saved = run(399, false, false) == 0;
        for (uint32_t f = 400; f <= 400 + later; ++f)
          saved &= run(f, f == 400 + later, true) == (f == 400) && profile->Hash() != 0;
        want((name + (again ? ", rerun: the KO stands" : ": the KO stands")).c_str(), saved);
      }
      back(400);  // the KO was a wrong guess, the chord was not
      bool undone = true;
      for (uint32_t f = 400; f <= 400 + later; ++f)
        undone &= run(f, f == 400 + later, false) == 0;
      want((name + ", rollback removes the KO: a quit").c_str(), undone && !profile->Hash());
    }
    fresh();
    g.Set32(0x80002054, 0);
    g.Set32(0x805A00E0, 0);
    CHECK(!bad);
  }

  // The cleaner removes controller type from every transmitted row, and Brawl Online and Orca read
  // it from there. A Wii Remote declared at the barrier must not change the quit buttons here alone.
  setup->countdown_pad[1][0x3F] = 2;
  const auto wii = omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes);
  CHECK(wii && !omc_bpp0_check(status.peer.mode, bytes, wii, nullptr, 0, 3));
  CHECK(!profile->Start(bytes, wii));
  auto* remote = inputs.data() + OMC_BPP0_PAD_BYTES;
  remote[2] = 0x13;
  remote[3] = 0x40;
  remote[0x3F] = 2;
  omc_bpp0_clean(remote);
  profile->SetInputs(g, 200, inputs.data(), true);
  CHECK(!remote[0x3F] && !g.U8(flags));
  remote[2] = 0x11;
  remote[3] = 0x60;
  profile->SetInputs(g, 200, inputs.data(), true);
  CHECK(g.U8(flags) == 0x30);
  g.Set8(flags, 0);
  inputs.fill(0);
  setup->countdown_pad[1][0x3F] = 0;
  CHECK(omc_bpp0_setup_encode(setup.get(), bytes, sizeof bytes) == len);

  // The raw local chord must survive sampling even before the first simulation.
  GCPadStatus local{};
  local.isConnected = true;
  local.button = 0x1160;
  Pad(0, &local);
  g.Set32(0x80584084, 2);
  CHECK(profile->LocalPads(g, inputs.data(), inputs.size()) && inputs[2] == 0x11 && inputs[3] == 0x60);
  profile->SetInputs(g, 201, inputs.data(), false);
  CHECK(g.U8(flags) == 0x30 && !profile->Over(201, &result));
  profile->Ended("left:quit");
  CHECK(g.U8(flags) == 0x70);  // only now may the operator stop
  g.Set8(flags, 0);
  g.Set32(0x80584084, 2);
  for (const char* rule : {"1", "0", "2", "", static_cast<const char*>(nullptr)})
    PlayBack(g, bytes, len, rule, "1v1", "omc-0", rule && !std::strcmp(rule, "1"));
  PlayBack(g, bytes, len, "1", OMC_BPP0_FRIENDS, "omc-0", false);
  PlayBack(g, bytes, len, "1", "1v1", "omc-1", false);
  LeavesNothing(g);
  status.state = "idle";
  for (const char* mode : {"casual", "1v1", "private", "room", "friend", "invite"})
    TicketDecides(mode, mode[0] == 'c' || mode[0] == '1');
  status.state = "playing";
  WhoLeft(g, bytes, len);
  CHECK(!bad);
  g.Set32(0x80584084, 2);
  status.peer.mode = OMC_BPP0_FRIENDS;
  Connect(New, New, 0, false);
  CHECK(!profile->Load(bytes, len) && !profile->Start(bytes, len));
  profile->SetInputs(g, 120, inputs.data(), false);
  CHECK(g.U32(slots) == 0x1160 && !g.U8(flags) && g.U32(0x80584084) == 2);
  Detach();
}
