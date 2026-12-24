// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// Orca's additions to the on-screen messages, in Brawl Online builds (ORCA_BRAWL_ONLINE), where
// the messages themselves are the Brawl Online core's (BrawlOnline/UI/OnScreenDisplay.h). Other
// builds declare the same in VideoCommon/OnScreenDisplay.h. Include VideoCommon/OnScreenDisplay.h,
// not this header.

#pragma once

#ifdef ORCA_BRAWL_ONLINE

#include <functional>

#include "BrawlOnline/UI/OnScreenDisplay.h"

namespace OSD
{
// The joiner's status line (OnlineMatch.cpp): each one replaces the last. The core's MessageType
// has no entry of Orca's, so this is a value of its own, ahead of the core's typed messages.
constexpr MessageType ORCA_JOIN = static_cast<MessageType>(-1);

// Removes the message of this type from the screen (at the next DrawMessages).
void DiscardTypedMessage(MessageType type);

// An extra ImGui layer (the online overlay) drawn after the messages on every presented frame.
// Pass an empty function to clear it. `release` frees what the layer made with g_gfx: the backend
// calls it on the video thread as it shuts down, while its device is still alive.
void SetHostOverlay(std::function<void()> draw, std::function<void()> release = {});
void DrawHostOverlay();
// Outside BO mode the session overlay lays out its corners before drawing messages.
void DrawMessagesAndHostOverlay();
void ReleaseHostOverlay();
// Where this frame's messages end, so the host overlay can stay clear of them (0: none drawn).
// The core does not report it; OrcaOSD.cpp reads it off the core's message windows.
float MessagesBottom();
}  // namespace OSD

#endif  // ORCA_BRAWL_ONLINE
