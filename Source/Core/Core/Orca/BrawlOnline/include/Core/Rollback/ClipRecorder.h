// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's stand-in for the Brawl Online core's Core/Rollback/ClipRecorder.h (ORCA_BRAWL_ONLINE
// builds only): Orca renders no clips, so none ever opens (Open says why) and no frame is wanted.

#pragma once

#include <optional>
#include <string>

#include "Common/CommonTypes.h"

namespace Gprb::Clip
{
constexpr int DEFAULT_HEIGHT = 720;
constexpr int AUDIO_RATE = 48000;

inline std::optional<std::string> Open(const std::string&, int = DEFAULT_HEIGHT)
{
  return std::string("clip rendering is not part of this build");
}
inline std::optional<std::string> Close(bool = false)
{
  return std::nullopt;
}
inline bool IsOpen()
{
  return false;
}
inline void BeginSegment(u64)
{
}
inline void MarkSegmentEnd(u64)
{
}
inline u64 SegmentFrames()
{
  return 0;
}
inline u64 LastFrameTicks()
{
  return 0;
}
inline bool EndSegment()
{
  return false;
}
inline u64 FramesWritten()
{
  return 0;
}
inline std::string LastError()
{
  return {};
}
inline bool WantsFrames()
{
  return false;
}
}  // namespace Gprb::Clip
