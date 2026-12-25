// Actual Orca roster, picks, setup, barrier, L1 and vendored OMC1 session.
// The simulator supplies frame data directly, no Dolphin or game memory.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "mesh_api.h"
#include "Core/Omc/BrawlMatch.h"
#include "Core/Omc/Guest.h"
#include "Core/Omc/MatchState.h"
#include "Core/Omc/MeshSession.h"
#include "check.h"
#include "Core/Omc/Picks.h"
#include "Core/Orca/Games/Brawl/PPlus/TeamRules.h"
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <span>
#include <vector>
#include "omc/record.h"

namespace Omc
{
// BrawlMatch links these for the emulator path. Any use in this test is a bug.
bool Guest::Read(u32, void*, u32) const { std::abort(); }
bool Guest::Write(u32, const void*, u32) const { std::abort(); }
u8 Guest::U8(u32) const { std::abort(); }
u16 Guest::U16(u32) const { std::abort(); }
u32 Guest::U32(u32) const { std::abort(); }
void Guest::Set16(u32, u16) const { std::abort(); }
void Guest::Set32(u32, u32) const { std::abort(); }
std::optional<u32> Guest::Ptr(u32) const { std::abort(); }
std::string Guest::Str(u32, u32) const { std::abort(); }
int Guest::ReadFn(void*, u32, void*, u32) { std::abort(); }
int Guest::WriteFn(void*, u32, const void*, u32) { std::abort(); }
}

namespace
{
// Stand in only for the emulator's frame loop. MeshSession handles picks,
// SETUP, barrier validation, the full mesh, results and receipt verification.
struct Machine
{
  std::unique_ptr<Omc::MeshSession> mesh;
  omc_drv_host_v4 host;
  const omc_bpp0_l1* base;
  const omc_bpp0_fighter* extra;
  bool started = false;

  Omc::MatchState State() const
  {
    Omc::MatchState state;
    state.base = *base;
    state.count = mesh->Lineup().Roster().n_ports;
    std::copy_n(extra, 2, state.extra.begin());
    CHECK(state.Hash() == host.hash(host.ctx));
    return state;
  }

  // TeamSetup::CaptureBarrier (BrawlMatch.cpp) without RAM: the agreed record, the loaded
  // start values in ReadSetup's order (omc_bpp0_start_from_ram, stage_buttons, alt_costume.*,
  // task_order.*), then FEEDS_GPU, and the same TeamRules::CheckLoaded gate before sending.
  // The values are the fixture game's, the same ones the kit fixture's host holds.
  std::vector<u8> CaptureBarrier(std::span<const u8> initial) const
  {
    const auto& record = mesh->Setup().Record();
    CHECK(std::ranges::equal(initial, record));
    auto setup = std::make_unique<omc_bpp0_setup>();
    CHECK(!omc_bpp0_setup_decode(setup.get(), record.data(), record.size()) && !setup->n_start);
    const auto add = [&](const char* name, u32 value) {
      CHECK(!omc_bpp0_add_value(setup->start, &setup->n_start, name, value));
    };
    add("frame_delta", 0x3f800000);
    add("game_frame", 1);
    for (auto name : {"persistent_frame", "serial", "app_frame", "rng.0", "rng.1", "rng.2",
                      "start_point.0", "start_point.1", "start_point.2", "start_point.3",
                      "stage_buttons", "alt_costume.0", "alt_costume.1", "alt_costume.2",
                      "alt_costume.3", "task_order.0.game"})
      add(name, 0);
    add(Omc::FEEDS_GPU, 1);
    std::vector<u8> out(OMC_BPP0_MAX_SETUP);
    out.resize(omc_bpp0_setup_encode(setup.get(), out.data(), out.size()));
    CHECK(!out.empty() && Orca::UX::TeamRules::CheckLoaded(record, out));
    return out;
  }

  void Frame(u64 now, const void* pads, size_t len)
  {
    auto* s = mesh->Handle();
    const auto seat = mesh->Lineup().LocalPeer();
    if (started)
      omc_add_input_v4(s, seat, pads, len);
    for (const auto& event : mesh->Update(now))
    {
      host.event(host.ctx, &event);
      switch (event.type)
      {
      case OMC_CONNECTED:
      {
        Omc::Picks p;
        p.ready = true;
        p.character = seat + 1;
        p.costume = seat;
        p.stage = 2;
        CHECK(mesh->Propose({{seat, p}}));
        break;
      }
      case OMC_SETUP:
        CHECK(!host.load(host.ctx, event.data, event.len));
        if (mesh->Lineup().IsHost())
        {
          // Live.cpp AtStart: the host never accepts its own SETUP. At the held start it sends
          // the barrier, takes the library's checked record, applies it and votes READY.
          const auto barrier = CaptureBarrier({event.data, event.len});
          CHECK(!omc_barrier_v4(s, barrier.data(), barrier.size()));
          const auto* record = omc_session_record_v4(s);
          CHECK(record);
          size_t len = 0;
          const auto* loaded = omc_record_setup(record, &len);
          CHECK(loaded && std::ranges::equal(std::span(loaded, len), barrier));
          CHECK(!host.start(host.ctx, loaded, len));
          CHECK(!omc_ready_v4(s, State().Hash()));
        }
        else
        {
          CHECK(!omc_accept_v4(s));
        }
        break;
      case OMC_BARRIER:
        CHECK(!host.start(host.ctx, event.data, event.len));
        CHECK(!omc_ready_v4(s, State().Hash()));
        break;
      case OMC_START:
        started = true;
        break;
      case OMC_ADVANCE:
      {
        host.run(host.ctx, event.frame, event.data, event.len, event.rolling_back);
        const auto state = State();
        if (event.frame % OMC_BPP0_EVERY == 0)
          CHECK(!omc_add_hash_v4(s, event.frame, state.Hash()));
        omc_frame_done_v4(s, event.frame);
        if (!state.base.timer)
          CHECK(mesh->Finish(state, event.frame, false));
        break;
      }
      case OMC_RESULT:
        CHECK(mesh->Results().Verified());
        break;
      }
    }
  }
};
}

extern "C" ORCA_MESH_API OrcaGuest OrcaMesh(const omc_config_v4& c, const omc_callbacks_v4& io, const omc_drv_host_v4& host,
                   const omc_bpp0_l1& base, const omc_bpp0_fighter* extra, void (*on_void)(void*))
{
  auto* p = new Machine{{}, host, &base, extra};
  Omc::MeshDeclaration declared{c.mode, c.engine_release, 4, 4, 1, 1};
  p->mesh = Omc::MeshSession::Open(c, io, declared, [p, on_void](const Omc::Peers& peers) {
    return Omc::LiveResults(peers, "abcdef", 1, [p](Omc::ResultBytes bytes) {
      p->host.receipt(p->host.ctx, bytes.data(), bytes.size());
    }, [p, on_void](std::string_view signal) {
      CHECK(signal.find("matchVoid") != std::string_view::npos);
      on_void(p->host.ctx);
    });
  });
  CHECK(p->mesh);
  return {p, [](void* ctx, u64 now, const void* pads, size_t len) {
    static_cast<Machine*>(ctx)->Frame(now, pads, len);
  }, [](void* ctx) { delete static_cast<Machine*>(ctx); }};
}
