// SPDX-License-Identifier: MIT OR Apache-2.0
#include "OmcKitStateRing.h"
#include "check.h"
#include <deque>
#include <map>

using namespace OmcKit;
using detail::LoadAtBoundary;

static int value, saves, begins, ends, batches, size, distance;
static bool muted;
static std::map<int64_t, int> absolute;
static std::deque<std::pair<int64_t, int>> slots;

int main()
{
  detail::RingPort binding;
  StateRing ring{
      .begin = [](int) { ++begins; },
      .end = [] { ++ends; absolute.clear(); },
      .save = [](int64_t f) { ++saves; absolute[f] = value; },
      .load = [](uint32_t f) {
        if (!absolute.contains(f))
          return false;
        value = absolute.at(f);
        return true;
      }};
  auto p = binding.Bind(ring);
  p.begin(p.ctx, 7);
  value = 17;
  p.save(p.ctx, 0);
  p.save(p.ctx, 0);
  CHECK(saves == 1);
  value = 42;
  CHECK(!p.load(p.ctx, 0) && value == 42);
  CHECK(LoadAtBoundary(p, 0) && value == 17);
  CHECK(!p.load(p.ctx, 0));
  p.save(p.ctx, 0);
  p.resimulating(p.ctx, true);
  p.save(p.ctx, 0);
  CHECK(saves == 3);
  p.begin(p.ctx, 7);
  CHECK(begins == 2 && ends == 1 && !LoadAtBoundary(p, 0));
  p.end(p.ctx);
  p.end(p.ctx);
  CHECK(ends == 2);

  // BO: two sparse tags and a reserved newest slot. A second restore must
  // find the replacement tag, even though its frame number went backwards.
  p = binding.Bind({
      .save = [](int64_t f) {
        slots.emplace_front(f, value);
        if (slots.size() > 4)
          slots.pop_back();
      },
      .slots_back = [](uint32_t f) {
        for (int i = 0; i < int(slots.size()); ++i)
          if (slots[i].first == f)
            return i;
        return -1;
      },
      .load_back = [](int n) {
        distance = n;
        value = slots[n].second;
        return true;
      },
      .untagged = -9,
      .max_states = 4});
  p.begin(p.ctx, 2);
  value = 1;
  p.save(p.ctx, 100);
  value = 2;
  p.save(p.ctx, 109);
  p.save(p.ctx, 109);
  CHECK(!p.load(p.ctx, 100) && slots.size() == 2);
  CHECK(LoadAtBoundary(p, 100) && distance == 2 && value == 1 && slots.front().first == -9);
  value = 3;
  p.save(p.ctx, 100);
  value = 4;
  CHECK(LoadAtBoundary(p, 100) && distance == 1 && value == 3);
  CHECK(!LoadAtBoundary(p, 109));  // evicted by the pre-load push
  p.end(p.ctx);

  // Brawlback: one open batch through nested corrections; a failed load
  // must also close it, including when no frame will run afterwards.
  ring.has = [](uint32_t f) { return f != 9; };
  ring.expand = [](int n) { size = n; };
  ring.resim_begin = [] { ++batches; muted = true; };
  ring.resim_set = [](bool on) { muted = on; };
  p = binding.Bind(ring);
  p.begin(p.ctx, 7);
  CHECK(size == 9);
  p.save(p.ctx, 1);
  CHECK(!p.load(p.ctx, 1) && !LoadAtBoundary(p, 9) && batches == 0);
  CHECK(LoadAtBoundary(p, 1) && muted);
  p.resimulating(p.ctx, true);
  CHECK(LoadAtBoundary(p, 1) && batches == 1);
  p.resimulating(p.ctx, false);
  CHECK(!muted && !LoadAtBoundary(p, 8) && !muted && batches == 2);
  CHECK(LoadAtBoundary(p, 1) && batches == 3);
  CHECK(!LoadAtBoundary(p, 9) && !muted);
  CHECK(LoadAtBoundary(p, 1) && batches == 4);
  p.end(p.ctx);
  CHECK(!muted && !LoadAtBoundary(p, 1));
}
