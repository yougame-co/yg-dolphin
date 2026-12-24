// A tiny synchronous present event for the Qt replay test.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include <cstdint>
#include <functional>
#include <memory>

struct PresentInfo
{
  enum class PresentReason { Immediate, VideoInterfaceDuplicate };
  PresentReason reason = PresentReason::Immediate;
  uint64_t emulated_timestamp = 100;
};
namespace Common
{
using Callback = std::function<void(const PresentInfo&)>;
using EventHook = std::shared_ptr<Callback>;
}
struct VideoEvents
{
  struct Event
  {
    std::weak_ptr<Common::Callback> listener;
    Common::EventHook Register(Common::Callback fn)
    {
      auto hook = std::make_shared<Common::Callback>(std::move(fn));
      listener = hook;
      return hook;
    }
    void Trigger(PresentInfo info = {})
    {
      if (auto callback = listener.lock())
        (*callback)(info);
    }
  } after_present_event;
};
inline VideoEvents& GetVideoEvents()
{
  static VideoEvents events;
  return events;
}
