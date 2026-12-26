// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <string>

#include <imgui.h>

#include "Core/Omc/TeamRoom.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"

namespace Omc::TeamRoomPanel
{
// Video thread. The normal Wait roster takes over during fighter selection.
inline bool Draw(bool reset)
{
  namespace Kit = Orca::UX::Kit;
  namespace Entry = Orca::UX::TextEntry;
  using namespace Orca::UX::DialogInput;
  using Entry::Key;
  using TeamRoom::State;
  const auto page = TeamRoom::View();
  if (page.state != State::Waiting && page.state != State::Ready && page.state != State::Starting)
    return false;

  // Keep focus on the same action as people arrive. Enter on a disabled Ready never leaves.
  constexpr int READY = 0, LEAVE = 4;
  static int focus = READY;
  std::array<bool, 5> enabled{true, false, false, false, true};
  for (int port = 1; port < 4; ++port)
  {
    const auto& seat = page.seats[port];
    enabled[port] = page.can_change_team && seat.occupied && !seat.away && seat.team < 2 &&
                    (page.seats[0].you || seat.you);
  }
  if (reset || !enabled[focus])
    focus = READY;
  int pressed = -1;
  for (const auto& event : Entry::Drain())
  {
    if (event.spent || (event.pad && !event.pad_released))
      continue;
    const auto key = event.key;
    if (key == Key::Escape || key == Key::Enter)
    {
      pressed = key == Key::Escape ? LEAVE : focus;
      break;
    }
    if (event.pad && !event.from_centre)
      continue;
    const bool next = key == Key::Down || key == Key::Right || (key == Key::Tab && !event.shift);
    if (next || key == Key::Up || key == Key::Left || key == Key::Tab)
    {
      do
        focus = (focus + (next ? 1 : 4)) % 5;
      while (!enabled[focus]);
    }
  }

  const ImVec2 size = ImGui::GetIO().DisplaySize;
  const float u = std::min(Orca::UX::OverlayUnit(size.y), size.x / 124);
  if (u <= 0)
    return true;
  const auto pt = [&](float x, float y) {
    return ImVec2(size.x / 2 + x * u, size.y / 2 + y * u);
  };
  ImGui::SetNextWindowPos({0, 0});
  ImGui::SetNextWindowSize(size);
  ImGui::Begin("##omc-room", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
               ImGuiWindowFlags_NoScrollWithMouse);
  Entry::SetFormRect(pt(-58, -40).x, pt(-58, -40).y, pt(58, 40).x, pt(58, 40).y);
  auto* dl = ImGui::GetForegroundDrawList();
  dl->AddRectFilled({0, 0}, size, IM_COL32(4, 10, 24, 198));
  Kit::Plate(dl, pt(-58, -40), pt(58, 40), u, Kit::Tone::Panel);
  Kit::Title(dl, pt(0, -37), u, page.code.empty() ? "Opening room..." : "Room  " + page.code,
             6, Kit::Align::Centre);
  const auto button = [&](int item, float x, float y, float width, const char* label, bool on) {
    const auto a = pt(x, y), b = pt(x + width, y + 7);
    const auto pointer = PointerOn(a.x, a.y, b.x, b.y);
    if (on && (pointer == Pointer::Hover || pointer == Pointer::Click))
      focus = item;
    if (on && pointer == Pointer::Click && pressed < 0)
      pressed = item;
    Kit::Plate(dl, a, b, u, !on ? Kit::Tone::Grey :
                            focus == item ? Kit::Tone::Gold : Kit::Tone::Blue);
    Kit::Label(dl, pt(x + width / 2, y + 1.8f), u, label, 3.3f, Kit::Align::Centre);
  };
  for (int port = 0; port < 4; ++port)
  {
    const auto& seat = page.seats[port];
    const float y = -27.f + 10.f * port;
    const bool team = seat.team < 2;
    const auto tone = seat.occupied ? Kit::PortTone(team ? seat.team : port) : Kit::Tone::Grey;
    Kit::Plate(dl, pt(-54, y), pt(54, y + 9), u, tone);
    const auto tag = "P" + std::to_string(port + 1) + (!team ? "" : seat.team ? " Blue" : " Red");
    Kit::Label(dl, pt(-51, y + 2.7f), u, tag, 3.4f);
    dl->PushClipRect(pt(-34, y), pt(4, y + 9), true);
    Kit::Label(dl, pt(-33, y + 2.7f), u, seat.occupied ? seat.name : "Open", 3.4f);
    dl->PopClipRect();
    if (seat.you)
      Kit::Label(dl, pt(5, y + 2.7f), u, "You", 3.4f);
    if (seat.away || seat.ready)
      Kit::Label(dl, pt(24, y + 2.7f), u, seat.away ? "Away" : "Ready", 3, Kit::Align::Right);
    if (enabled[port] && port > 0)
      button(port, 26, y + 1, 26, "Change team", true);
  }
  const bool starting = page.state == State::Starting;
  const auto hint = !page.text.empty() ? page.text :
                    page.can_find_pair ? "Search together or invite two more players" :
                    starting ? "Waiting for everyone to be ready..." :
                    page.state == State::Ready ? "Press Ready to play" : "Waiting for players...";
  Kit::Label(dl, pt(0, 16), u, hint, 3.4f, Kit::Align::Centre);
  button(READY, -47, 26, 45, page.can_find_pair ? "Find opponents" : "Ready",
         page.can_find_pair || page.state == State::Ready);
  button(LEAVE, 2, 26, 45, "Leave", true);
  ImGui::End();

  if (pressed >= 0)
  {
    Entry::ChangePage();
    if (pressed == LEAVE)
      TeamRoom::RequestLeave();
    else if (pressed == READY && page.can_find_pair)
      TeamRoom::FindPair();
    else if (pressed == READY && page.state == State::Ready)
      TeamRoom::Ready();
    else if (pressed == READY)
      return true;
    else if (page.seats[pressed].you)
      TeamRoom::SetTeam(1 - page.seats[pressed].team);
    else
      TeamRoom::SetTeamForPort(pressed, 1 - page.seats[pressed].team);
  }
  return true;
}
}  // namespace Omc::TeamRoomPanel
