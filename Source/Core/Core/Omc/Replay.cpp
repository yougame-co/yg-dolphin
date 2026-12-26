// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Match.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/Config/Config.h"
#include "Common/Logging/Log.h"
#include "Common/Version.h"
#include "Core/BroadcastSink.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/HW/CPU.h"
#include "Core/Omc/Feed.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/Records.h"
#include "Core/Orca/Mod.h"
#include "Core/Orca/Status.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"
#include "Core/Rollback/ReplayStream.h"
#include "Core/System.h"
#include "omc/record.h"

namespace Omc
{
namespace
{
// A fighter's memory, as Brawl Online's replays record it every frame (FTSP): each chain step but
// the last adds and reads a pointer, the last only adds; zeros where one does not resolve.
struct Block
{
  const char* name;
  bool from_fighter;
  std::array<s32, 6> chain;  // -1 ends it
  u16 size;
};
constexpr s32 END = -1;
constexpr Block Module(const char* name, s32 index, u16 size)
{
  return {name, true, {0x60, 0xD8, 4 * index, 0, END, END}, size};
}
constexpr std::array BLOCKS{
    Block{"entry", false, {0, END, END, END, END, END}, 0x80},
    Block{"owner", false, {0x28, 0, 0, END, END, END}, 0x100},
    Block{"fighter", true, {0, END, END, END, END, END}, 0x180},
    Module("motion", 2, 0x170),
    Module("posture", 3, 0x78),
    Module("ground", 4, 0x58),
    Module("situation", 5, 0x3C),
    Module("collisionAttack", 7, 0xA0),
    Module("collisionHit", 8, 0x80),
    Module("collisionShield", 9, 0x54),
    Module("damage", 14, 0xAC),
    Module("stop", 17, 0x24),
    Module("controller", 23, 0x14),
    Module("workManage", 25, 0x30),
    Module("status", 28, 0xA4),
    Module("kinetic", 31, 0x20),
    Block{"lCancel", true, {0x60, 0xD8, 100, 0x20, 0x14, 0xA8}, 8},
};

void AppendFighter(const Guest& g, u32 port, std::vector<u8>& row)
{
  const auto entries = g.Ptr(0x80624780);
  const u32 count = std::min<u32>(g.U32(0x80624784), 16);
  std::optional<u32> entry;
  for (u32 k = 0; entries && k < count && !entry; ++k)
  {
    const u32 e = *entries + k * 0x244;
    if (g.U32(e + 0x58) == port && g.Ptr(e + 0x28))
      entry = e;
  }
  const auto fighter = entry ? g.Ptr(*entry + 0x34 + 8 * (g.U8(*entry + 0x0A) & 3)) : std::nullopt;
  for (const Block& block : BLOCKS)
  {
    const size_t at = row.size();
    row.resize(at + block.size);
    std::optional<u32> a = block.from_fighter ? fighter : entry;
    size_t i = 0;
    for (; a && i + 1 < block.chain.size() && block.chain[i + 1] != END; ++i)
      a = g.Ptr(*a + static_cast<u32>(block.chain[i]));
    if (a)
      g.Read(*a + static_cast<u32>(block.chain[i]), row.data() + at, block.size);
  }
}

}  // namespace

bool ReplayNoPause(const omc_record* in)
{
  const char* rule = omc_record_get(in, "no_pause");
  return rule && std::string_view(rule) == "1";
}

std::optional<u8> ReplayL1Slots(const omc_record* in, size_t ports)
{
  if (!ports || ports > 4)
    return std::nullopt;
  const char* version = omc_record_get(in, "orca_l1");
  if (!version || std::string_view(version) == "0")
    return 2;
  if (std::string_view(version) == "1" && ports > 2)
    return static_cast<u8>(ports);
  return std::nullopt;
}

bool SetProofFormat(omc_record* out, u32 first, std::span<const u8> ports, u8 l1_slots)
{
  if (ports.empty() || ports.size() > 4 ||
      (l1_slots != 2 && (l1_slots < 3 || l1_slots != ports.size())) ||
      std::ranges::any_of(ports, [](u8 p) { return p >= 4; }))
    return false;
  std::vector<omc_proof_column> columns;
  std::vector<std::string> names;
  names.reserve(ports.size() * (7 + BLOCKS.size()));
  if (l1_slots == 2)
  {
    columns.assign(std::begin(omc_bpp0_proof_columns), std::end(omc_bpp0_proof_columns));
  }
  else
  {
    columns = {{"l1.version", 1}, {"l1.count", 1}};
    const auto* base = omc_bpp0_proof_columns;
    columns.insert(columns.end(), base, base + 6);
    for (const u8 port : ports)
    {
      for (const auto& field : std::span(base + 6, 7))
      {
        names.push_back(fmt::format("p{}{}", port, field.name + 2));
        columns.push_back({names.back().c_str(), field.bytes});
      }
    }
  }
  for (const u8 port : ports)
  {
    for (const auto& block : BLOCKS)
    {
      names.push_back(fmt::format("p{}.mem.{}", port, block.name));
      columns.push_back({names.back().c_str(), block.size});
    }
  }
  return omc_record_proof_format(out, first, columns.data(), static_cast<int>(columns.size())) == 0;
}

namespace
{
class Replay final : public Match
{
public:
  Replay(omc_record* in, std::string out_path) : m_in(in), m_path(std::move(out_path))
  {
    Configure();
  }

  Replay(FollowFeed::Prefix prefix, std::unique_ptr<FeedInput> input, std::string out_path)
      : m_path(std::move(out_path)), m_feed(prefix), m_input(std::move(input))
  {
  }

  void StopReplay() override
  {
    if (m_input)
    {
      Broadcast::StopReplay();
      Core::SetIsThrottlerTempDisabled(false);
      m_input.reset();
    }
  }

private:
  using Clock = std::chrono::steady_clock;
  static constexpr double PAUSED_SHOWN_MS = 1500;

  void Configure()
  {
    size_t size = 0;
    const u8* setup = omc_record_setup(m_in, &size);
    if (!setup || omc_bpp0_setup_decode(&m_setup, setup, size) != 0)
    {
      Fail("no setup record of this profile");
      return;
    }
    int n_ports = 0;
    u16 bytes = 0;
    if (omc_record_inputs(m_in, &m_first, &m_frames, m_ports.data(), &n_ports, &bytes) != 0 ||
        bytes != OMC_BPP0_PAD_BYTES || n_ports > 4 || (!m_feed && m_frames == 0))
    {
      Fail("no inputs of this profile");
      return;
    }
    m_ports_n = static_cast<u32>(n_ports);
    const auto ports = std::span(m_ports).first(m_ports_n);
    const auto slots = ReplayL1Slots(m_in, ports.size());
    if (!slots || std::ranges::any_of(ports, [](u8 p) { return p >= 4; }))
    {
      Fail("unsupported L1 or ports");
      return;
    }
    m_l1_limit = *slots;
    const int memory = omc_bpp0_start_memory(&m_setup);
    if (memory < 0)
      return Fail("unsupported recorded start rule");
    m_start_memory = memory == 1;
    m_no_pause = ReplayNoPause(m_in);
    // Feeds are cup matches: like the players' games (Live, OMC0_START), no quit chord either.
    m_no_quit = m_feed.has_value();
    if (m_l1_limit > 2)
    {
      u32 mask = 0;
      for (const u8 port : ports)
        mask |= 1u << port;
      if (mask != PlayedPorts(m_setup))
      {
        Fail("input ports differ from setup");
        return;
      }
      omc_record_set(m_out, "orca_l1", "1");
    }
    for (const char* key : {"contract", "profile", "mode", "fingerprint", "no_pause"})
    {
      if (const char* value = omc_record_get(m_in, key))
        omc_record_set(m_out, key, value);
    }
    if (n_ports > 2 || omc_record_get(m_in, "queue"))
    {
      for (const char* key : {"queue", "teams", "share_replay"})
      {
        if (const char* value = omc_record_get(m_in, key))
          omc_record_set(m_out, key, value);
      }
    }
    static const std::string build = "Orca " + std::string(Orca::Mod::EngineVersion()) + " " +
                                       Common::GetScmRevGitStr().substr(0, 10);
    omc_record_set(m_out, "build", build.c_str());
    omc_record_set_setup(m_out, setup, size);
    omc_record_input_format(m_out, m_first, m_ports.data(), n_ports, OMC_BPP0_PAD_BYTES);
    if (EnvVar("OMC_PROOF") == "1")
      m_proof = SetProofFormat(m_out, m_first, ports, m_l1_limit);
    m_next = m_first;
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} frames from game frame {}, waiting for a match", m_frames,
                   m_first);
  }

  // The app or the player stopped the game while this thread holds it. A pause of theirs waits
  // here.
  bool Stopped(Core::System& system)
  {
    auto& cpu = system.GetCPU();
    if ((!cpu.IsStepping() || cpu.WaitForResume()) && cpu.GetState() != CPU::State::PowerDown &&
        Core::GetState(system) != Core::State::Stopping)
    {
      return false;
    }
    Fail("playback stopped");
    return true;
  }

  // Start pauses a record the player opened, and Start resumes it. The picture stays, and the
  // overlay over it goes on. False: the game was stopped meanwhile.
  bool HoldWhilePaused(Core::System& system)
  {
    if (!m_start.Fresh(ReadLocalPad().button))
      return true;
    NOTICE_LOG_FMT(ROLLBACK, "omc: the replay is paused before frame {}", m_next);
    Orca::UX::ShowToast("Paused", PAUSED_SHOWN_MS);
    do
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
      if (Stopped(system))
        return false;
      Orca::UX::RepresentDuringStall(Orca::UX::StallPresentPacer::START_MS);
      Core::UpdateInputGate(!Config::Get(Config::MAIN_INPUT_BACKGROUND_INPUT),
                            Config::Get(Config::MAIN_LOCK_CURSOR));
    } while (!m_start.Fresh(ReadLocalPad().button));
    NOTICE_LOG_FMT(ROLLBACK, "omc: the replay goes on");
    return true;
  }

  bool Poll(Core::System& system)
  {
    if (Stopped(system))
      return false;
    if (m_feed->Ended())
      return true;
    const auto before = m_feed->Next();
    const std::string error = m_input->Poll(*m_feed);
    if (!error.empty() || !m_feed->Error().empty())
    {
      Fail(error.empty() ? m_feed->Error().c_str() : error.c_str());
      return false;
    }
    if (before != m_feed->Next() || m_last_data == Clock::time_point{})
      m_last_data = Clock::now();
    if (Clock::now() - m_last_data > std::chrono::seconds(150))
    {
      Fail(Rollback::ReplayStream::FOLLOW_CUT);
      return false;
    }
    return true;
  }

  void Idle(Core::System& system, const Guest&, bool boundary) override
  {
    if (!m_feed || m_finished || !boundary)
      return;
    Core::SetIsThrottlerTempDisabled(true);
    Poll(system);
  }

  bool Prepare(Core::System& system, const Guest&, u32) override
  {
    if (m_feed && !m_finished)
    {
      while (!m_feed->Record())
      {
        if (!Poll(system))
          return false;
        if (!m_feed->Record())
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      m_in = m_feed->Record();
      Configure();
    }
    return !m_finished;
  }

  void ReportFrame(u32 behind)
  {
    const u32 played = m_next - m_first;
    if (!m_catching && !m_drawing)
    {
      // Never publish the scripted menus or an unverified start.
      Broadcast::StartReplay();
      Orca::Status::Line(fmt::format("orca replay live {}", m_next));
    }
    m_drawing = !m_catching;
    if (played % 15 == 0)
    {
      if (m_catching)
        Orca::Status::Line(fmt::format("orca replay catchup {} {}", m_next, m_feed->Next() - 90));
      Orca::Status::Line(fmt::format("orca replay time {} {}", m_next, played * 1000 / 60));
    }
    if (played % 600 == 0)
      Orca::Status::Line(fmt::format("orca replay at {} of {} behind {} checked 1 mismatched 0",
                                    m_next, m_feed->Next(), behind));
  }

  void ReportEnd(bool ok, const char* why)
  {
    const u32 played = m_next - m_first;
    Orca::Status::Line(fmt::format("orca replay time {} {}", m_next, played * 1000 / 60));
    Orca::Status::Line(fmt::format(
        "orca replay done {} frames={} checked={} mismatched={} verification=start-only why={}",
        ok ? "ok" : "fail", played, m_start_checked ? 1 : 0, m_start_mismatch ? 1 : 0, why));
    INFO_LOG_FMT(ROLLBACK, "omc: watched {} rows, input hash {:016x}", played,
                 played ? omc_record_input_hash(m_out, m_next - 1) : 0);
  }

  bool AwaitInputs(Core::System& system)
  {
    // One send per second. Buffer a second and a half on start or starvation,
    // then let the buffer oscillate with the sender, without pausing every batch.
    constexpr u32 delay = 90;
    for (;;)
    {
      if (!Poll(system))
        return false;
      m_frames = m_feed->Next() - m_first;
      const u32 behind = m_feed->Next() - m_next;
      if (!behind)
        m_buffering = true;
      if (m_feed->Ended() || !m_buffering || behind >= delay)
      {
        m_buffering = false;
        m_catching = !m_feed->Ended() && behind > (m_catching ? delay : 150);
        Core::SetIsThrottlerTempDisabled(m_catching);
        if (behind)
          ReportFrame(behind);
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  bool AtStart(Core::System&, const Guest& g) override
  {
    const std::string difference = SetupDifference(g, m_setup);
    // OMC0 kit comparisons report the emulator's own pre-barrier setup.
    // In OMC1 the committed SETP must survive playback byte for byte.
    if (m_l1_limit == 2)
      StoreOwnSetup(g);
    std::string skipped, refused;
    if ((m_start_memory && m_seed_failed) ||
        !WriteBarrier(g, m_setup, m_start_memory, &refused, &skipped))
    {
      Fail("could not apply the recorded match start");
      return false;
    }
    MatchState l1;
    const u64 start = ReadL1(g, &l1);
    omc_record_set_start_l1(m_out, start);
    if (m_feed)
    {
      u64 expected = 0;
      m_start_checked = omc_record_start_l1(m_in, &expected) == 0;
      m_start_mismatch = m_start_checked && start != expected;
      // As a guest does: the start hash decides, and a refused value or task is only logged below.
      if (!m_start_checked || m_start_mismatch)
      {
        ERROR_LOG_FMT(ROLLBACK, "omc: live start {:016x}, expected {:016x}; refused: {}", start,
                      expected, refused.empty() ? "none" : refused);
        Fail("live start hash mismatch");
        return false;
      }
      Orca::Status::Line(fmt::format("orca replay start build={} game=RSBE01 first={} origin={:016x}",
                                    Orca::Mod::EngineVersion(), m_first, start));
    }
    NOTICE_LOG_FMT(ROLLBACK, "omc: barrier; setup differs in: {}; refused: {}{}",
                   difference.empty() ? "nothing" : difference, refused.empty() ? "none" : refused,
                   skipped.empty() ? "" : "; menu task skipped: " + skipped);
    return true;
  }

  void NextFrame(Core::System& system, const Guest& g) override
  {
    // The harness's sync test or bench rolled back here (offline re-run cost runs): the frames from
    // there run again with their recorded inputs. The state is already the earlier frame's, so the
    // frame that just ended is recorded when its re-run ends instead.
    if (const int back = Rollback::Harness::TakeRewind(); back > 0)
      m_next = m_next - m_first > static_cast<u32>(back) ? m_next - static_cast<u32>(back) : m_first;
    else if (m_next != m_first && !Record(g, m_next - 1))
      return;
    if (m_feed ? !AwaitInputs(system) : ReplayOpenedByPlayer() && !HoldWhilePaused(system))
      return;
    const u8* input = omc_record_input(m_in, m_next);
    if (!input)
    {
      End();
      if (m_feed && !m_feed->Ended())
        Fail("missing live input");
      else
        Finish(m_feed ? "live feed ended" : "the record ended");
      return;
    }
    omc_record_add_input(m_out, m_next++, input);
    for (u32 i = 0; i < m_ports_n; ++i)
    {
      if (m_ports[i] < 4)
        std::memcpy(m_pads[m_ports[i]].data(), input + i * OMC_BPP0_PAD_BYTES, OMC_BPP0_PAD_BYTES);
    }
  }

  void Left() override
  {
    if (m_feed)
      Fail("game left the match before the live feed ended");
    else
      Finish("the game left the match");
  }

  // Stored checkpoints can be sparse. Look up the frame that actually ran, including
  // after a harness rewind, independently of the interval used for our output.
  std::optional<u64> Checkpoint(u32 frame) const
  {
    u32 lo = 0, hi = omc_record_hash_count(m_in);
    while (lo < hi)
    {
      const u32 mid = lo + (hi - lo) / 2;
      u32 at;
      u64 hash;
      if (omc_record_hash_at(m_in, mid, &at, &hash) != 0)
        break;
      if (at == frame)
        return hash;
      if (at < frame)
        lo = mid + 1;
      else
        hi = mid;
    }
    return std::nullopt;
  }

  bool Record(const Guest& g, u32 frame)
  {
    const auto expected = m_feed ? std::nullopt : Checkpoint(frame);
    if (!expected && !m_proof && frame % OMC_BPP0_EVERY != 0)
      return true;
    MatchState l1;
    const u64 hash = ReadL1(g, &l1);
    if (expected && hash != *expected)
    {
      const auto message = fmt::format("Replay stopped at frame {}.", frame);
      ERROR_LOG_FMT(ROLLBACK, "omc: {} L1 {:016x}, expected {:016x}", message, hash, *expected);
      Orca::UX::ShowToast(message);
      Orca::Status::Error("desync", message);
      AbortAttempt();
      return false;
    }
    if (frame % OMC_BPP0_EVERY == 0)
    {
      omc_record_add_hash(m_out, frame, hash);
      // A feed has no checkpoints of its own to compare with: the log can be held against a player's.
      if (m_feed)
        INFO_LOG_FMT(ROLLBACK, "omc: watched frame {}: {:016x}", frame, hash);
    }
    if (!m_proof)
      return true;
    if (m_l1_limit == 2)
    {
      m_row.resize(OMC_BPP0_PROOF_BYTES);
      omc_bpp0_proof_row(&l1.base, m_row.data());
    }
    else
    {
      const auto proof = l1.Proof();
      m_row.assign(proof.begin(), proof.end());
    }
    for (u32 i = 0; i < m_ports_n; ++i)
      AppendFighter(g, m_ports[i], m_row);
    omc_record_add_proof(m_out, frame, m_row.data());
    return true;
  }

  // As it was before the recorded start values went in, so the kit can tell them apart.
  void StoreOwnSetup(const Guest& g)
  {
    const auto own = std::make_unique<omc_bpp0_setup>(m_setup);
    std::vector<u8> encoded(OMC_BPP0_MAX_SETUP);
    size_t size = 0;
    if (ReadSetup(g, own.get(), m_start_memory))
      size = omc_bpp0_setup_encode(own.get(), encoded.data(), encoded.size());
    if (size == 0)
      WARN_LOG_FMT(ROLLBACK, "omc: the game's own setup could not be read");
    else
      omc_record_set_setup(m_out, encoded.data(), size);
  }

  void Fail(const char* why)
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: {}", why);
    if (m_feed)
      ReportEnd(false, why);
    StopReplay();
    End();
    m_finished = true;
  }

  void Finish(const char* why)
  {
    if (m_feed)
    {
      // A live feed carries only the start L1. Do not claim checkpoint agreement
      // or archive a watched match. The offline fixture can save a proof for comparison.
      const bool save = !m_path.empty();
      if (save && !Records::Save(m_out, m_path))
        return Fail("could not save offline proof");
      NOTICE_LOG_FMT(ROLLBACK, "omc: {} after {} of {} frames", why, m_next - m_first, m_frames);
      ReportEnd(true, why);
      StopReplay();
      m_finished = true;
      return;
    }
    // What the replay's record has in common with the one played: equal checkpoints mean the
    // replay played the same match (re-runs included, under YG_SYNCTEST or YG_BENCH).
    omc_compare compare{};
    const int differs = omc_record_compare(m_in, m_out, &compare);
    NOTICE_LOG_FMT(ROLLBACK, "omc: replay vs record: {} checkpoints compared, {}", compare.compared_hashes,
                   differs == 0 ? std::string("all equal") :
                   compare.hash_mismatch ? fmt::format("FIRST DIFFERENT at frame {}", compare.first_bad_hash) :
                                           std::string("nothing equal to compare"));
    // An offline cost run (YG_SNAPTIME, YG_SYNCTEST) that plays to the record's end logs here.
    Rollback::Diag::LogSummary();
    Rollback::Harness::LogResult(Rollback::Harness::ShownFrame());
    const bool saved = Records::Save(m_out, m_path);
    NOTICE_LOG_FMT(ROLLBACK, "omc: {} after {} of {} frames; {}", why, m_next - m_first, m_frames,
                   saved ? "result saved" : "the result could not be saved");
    m_finished = true;
  }

  omc_record* m_in = nullptr;
  omc_record* m_out = omc_record_new();
  std::string m_path;
  std::optional<FollowFeed> m_feed;
  std::unique_ptr<FeedInput> m_input;
  Clock::time_point m_last_data{};
  StartPress m_start;
  bool m_buffering = true;
  bool m_catching = false;
  bool m_drawing = false;
  bool m_start_checked = false;
  bool m_start_mismatch = false;
  u32 m_first = 0, m_frames = 0, m_next = 0, m_ports_n = 0;
  std::array<u8, OMC_MAX_PORTS> m_ports{};
  std::vector<u8> m_row;
  bool m_proof = false;
};
}  // namespace

std::unique_ptr<Match> MakeFollowReplay(FollowFeed::Prefix prefix, std::unique_ptr<FeedInput> input,
                                       std::string proof)
{
  return std::make_unique<Replay>(prefix, std::move(input), std::move(proof));
}

std::unique_ptr<Match> MakeReplay(const std::string& in, const std::string& out)
{
  omc_record* record = Records::Load(in);
  if (record && !out.empty())
    return std::make_unique<Replay>(record, out);
  ERROR_LOG_FMT(ROLLBACK, "omc: {}", record ? "OMC_OUT is not set" : "OMC_REPLAY is no match record");
  omc_record_free(record);
  return nullptr;
}
}  // namespace Omc
