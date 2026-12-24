// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Match.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Common/Version.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/Records.h"
#include "Core/Orca/Mod.h"
#include "Core/Rollback/Diag.h"
#include "Core/Rollback/Harness.h"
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
  Replay(omc_record* in, std::string out_path) : m_in(in), m_out(omc_record_new()), m_path(out_path)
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
        bytes != OMC_BPP0_PAD_BYTES || n_ports > 4 || m_frames == 0)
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
    m_no_pause = ReplayNoPause(m_in);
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

private:
  bool Prepare(Core::System&, const Guest&, u32) override { return !m_finished; }

  bool AtStart(Core::System&, const Guest& g) override
  {
    const std::string difference = SetupDifference(g, m_setup);
    // OMC0 kit comparisons report the emulator's own pre-barrier setup.
    // In OMC1 the committed SETP must survive playback byte for byte.
    if (m_l1_limit == 2)
      StoreOwnSetup(g);
    std::string skipped;
    const std::string refused = WriteBarrier(g, m_setup, &skipped);
    MatchState l1;
    omc_record_set_start_l1(m_out, ReadL1(g, &l1));
    NOTICE_LOG_FMT(ROLLBACK, "omc: barrier; setup differs in: {}; refused: {}{}",
                   difference.empty() ? "nothing" : difference, refused.empty() ? "none" : refused,
                   skipped.empty() ? "" : "; menu task skipped: " + skipped);
    return true;
  }

  void NextFrame(Core::System&, const Guest& g) override
  {
    // The harness's sync test or bench rolled back here (offline re-run cost runs): the frames from
    // there run again with their recorded inputs. The state is already the earlier frame's, so the
    // frame that just ended is recorded when its re-run ends instead.
    if (const int back = Rollback::Harness::TakeRewind(); back > 0)
      m_next = m_next - m_first > static_cast<u32>(back) ? m_next - static_cast<u32>(back) : m_first;
    else if (m_next != m_first)
      Record(g, m_next - 1);
    const u8* input = omc_record_input(m_in, m_next);
    if (!input)
    {
      End();
      Finish("the record ended");
      return;
    }
    omc_record_add_input(m_out, m_next++, input);
    for (u32 i = 0; i < m_ports_n; ++i)
    {
      if (m_ports[i] < 4)
        std::memcpy(m_pads[m_ports[i]].data(), input + i * OMC_BPP0_PAD_BYTES, OMC_BPP0_PAD_BYTES);
    }
  }

  void Left() override { Finish("the game left the match"); }

  void Record(const Guest& g, u32 frame)
  {
    if (!m_proof && frame % OMC_BPP0_EVERY != 0)
      return;
    MatchState l1;
    const u64 hash = ReadL1(g, &l1);
    if (frame % OMC_BPP0_EVERY == 0)
      omc_record_add_hash(m_out, frame, hash);
    if (!m_proof)
      return;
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
  }

  // As it was before the recorded start values went in, so the kit can tell them apart.
  void StoreOwnSetup(const Guest& g)
  {
    const auto own = std::make_unique<omc_bpp0_setup>(m_setup);
    std::vector<u8> encoded(OMC_BPP0_MAX_SETUP);
    size_t size = 0;
    if (ReadSetup(g, own.get()))
      size = omc_bpp0_setup_encode(own.get(), encoded.data(), encoded.size());
    if (size == 0)
      WARN_LOG_FMT(ROLLBACK, "omc: the game's own setup could not be read");
    else
      omc_record_set_setup(m_out, encoded.data(), size);
  }

  void Fail(const char* why)
  {
    ERROR_LOG_FMT(ROLLBACK, "omc: {} in the record", why);
    m_finished = true;
  }

  void Finish(const char* why)
  {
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

  omc_record* m_in;
  omc_record* m_out;
  std::string m_path;
  u32 m_first = 0, m_frames = 0, m_next = 0, m_ports_n = 0;
  std::array<u8, OMC_MAX_PORTS> m_ports{};
  std::vector<u8> m_row;
  bool m_proof = false;
};
}  // namespace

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
