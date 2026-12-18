// Copyright 2014 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <functional>
#include <optional>

#include "Common/CommonTypes.h"

#ifdef ORCA_BRAWL_ONLINE
#include "InputCommon/GCPadStatus.h"
#endif

struct GCPadStatus;

namespace GCAdapter
{
void Init();
// Orca: read the adapter whatever this run's serial ports are set to. Call before Init().
void AlwaysWant();
bool IsInitialized();
void ResetRumble();
void Shutdown();
void SetAdapterCallback(std::function<void(void)> func);

// Buttons have PAD_GET_ORIGIN set on new connection
// Netplay and CSIDevice_GCAdapter make use of this.
GCPadStatus Input(int chan);
// Orca: the newest reading without taking a new connection's origin (which stays the frame read's), for a
// sampler on another thread. Same lock as Input.
GCPadStatus PeekInput(int chan);
// One port's 9 payload bytes (a connected controller's) as a pad: the decoding Input() uses.
GCPadStatus DecodeChannel(const u8* channel_data);

void Output(int chan, u8 rumble_command);
bool IsDetected(const char** error_message);
bool DeviceConnected(int chan);
// The controller's state at rest, or nullopt with none plugged in.
std::optional<GCPadStatus> Origin(int chan);
void ResetDeviceType(int chan);

// Callable from any thread. Returns 0 when the adapter is not detected.
double GetCurrentPollRate();

#ifdef ORCA_BRAWL_ONLINE
// Supply one adapter payload at a known instant for reconnect tests.
void ProcessPayloadForTest(const u8* data, std::size_t size, Clock::time_point now);

// Brawl Online core API surface, inert until the online port wires it: no timestamped payloads
// are kept (callers read Input), and no hook is ever called.
inline std::optional<GCPadStatus> InputAt(int, Clock::time_point)
{
  return std::nullopt;
}
using ReportHook = void (*)(int chan, const GCPadStatus& status, Clock::time_point t);
inline void SetReportHook(ReportHook)
{
}
#endif

}  // namespace GCAdapter
