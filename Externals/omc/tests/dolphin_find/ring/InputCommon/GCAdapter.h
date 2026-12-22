#pragma once
namespace GCAdapter
{
inline bool plugged;
inline bool DeviceConnected(int p) { return plugged && p == 1; }
}
