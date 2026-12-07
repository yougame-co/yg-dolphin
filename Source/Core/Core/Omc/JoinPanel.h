// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// "Play by Join Code", over the game: host a match or type the code of one, or find an opponent through
// YouGame. While it is open it has the keyboard and the pads (UX/TextEntry.h). It only shows and asks;
// Live.cpp does the rest.

#pragma once

#include <string>

namespace Omc::JoinPanel
{
enum class Choice
{
  None,
  Find,
  Host,
  Join,
  SignOut,
  Cancel,   // no longer waiting for the other player
  Offline,  // closed
  Open,     // Reopen
};
struct Answer
{
  Choice choice = Choice::None;
  std::string code;  // Join
};

// Any thread.
void Ask(std::string message = {}, std::string close = "Play offline");
// Waiting for the other player. `code`: what they type to join; `status` is shown when it is empty.
void Wait(std::string code, std::string status = "Connecting...");
void Close();
// Escape in the game's window. False: this run has no panel.
bool Reopen();
// What the player chose since the last call.
Answer Take();

// Video thread, inside an ImGui frame.
void Draw();
}  // namespace Omc::JoinPanel
