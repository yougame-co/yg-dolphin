#pragma once
namespace Core
{
template <typename F>
void QueueHostJob(F f, bool) { f(); }
enum class State { Uninitialized, Running, Paused, Stopping };
inline bool IsCPUThread() { return true; }
inline void SetIsThrottlerTempDisabled(bool) {}
inline State state = State::Running;
inline State GetState() { return state; }
class System;
inline State GetState(System&) { return state; }
inline int stops = 0;
inline void Stop(System&) { ++stops; }
}
