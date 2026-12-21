// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/BrawlOnlineOptIn.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <imgui.h>

#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"

namespace Orca::UX::BrawlOnlineOptIn
{
namespace
{
using TextEntry::Key;
using Clock = std::chrono::steady_clock;

constexpr std::string_view TITLE = "Brawl Online";
constexpr std::string_view LINE_OFF = "Play online with Brawl Online's players, on their servers.";
constexpr std::string_view TURN_ON = "Play on Brawl Online's servers on this PC";
constexpr std::string_view NOT_NOW = "Not now";
constexpr std::string_view CONTINUE = "Continue";
constexpr std::string_view TURN_OFF = "Stop using Brawl Online's servers on this PC";
// On: the panel goes on by itself after this long, so it never holds the game.
constexpr auto ON_TIMEOUT = std::chrono::seconds(8);

constexpr float PANEL_MAX_WIDTH = 76;
constexpr float PAD = 3;
constexpr float TITLE_SIZE = 5;
constexpr float TEXT_SIZE = 2.6f;
constexpr float BUTTON_SIZE = 3.0f;
constexpr float GAP = 1.4f;

struct Panel
{
  bool on = false;
  Done done;
  int focus = 0;  // 0: the first button, 1: the second
  int clicked = -1;
  int hovered = -1;  // the button the pointer moved onto (DialogInput::PointerOn)
  Clock::time_point opened = Clock::now();
  bool timing = true;  // on: the timeout runs until the player moves
};

std::mutex s_lock;
std::shared_ptr<Panel> s_panel;  // guarded by s_lock

std::array<std::string_view, 2> Buttons(bool on)
{
  return on ? std::array{CONTINUE, TURN_OFF} : std::array{TURN_ON, NOT_NOW};
}

Choice ChoiceOf(bool on, int button)
{
  if (on)
    return button == 0 ? Choice::Continue : Choice::TurnOff;
  return button == 0 ? Choice::TurnOn : Choice::NotNow;
}

std::string LineOf(const Panel& p)
{
  if (!p.on)
    return std::string(LINE_OFF);
  if (!p.timing)
    return "Using Brawl Online's servers on this PC.";
  const auto left = std::chrono::duration_cast<std::chrono::seconds>(
      ON_TIMEOUT - (Clock::now() - p.opened));
  return fmt::format("Using Brawl Online's servers on this PC. Continuing in {} s.",
                     std::max<long long>(1, left.count() + 1));
}

ImVec2 ButtonSize(float unit, std::string_view label)
{
  const ImVec2 text = Kit::Measure(Kit::LabelLook(unit, BUTTON_SIZE), label);
  return ImVec2(text.x + 2.8f * unit, text.y + 1.1f * unit);
}

// Lays the panel out from `top`, drawing it when `dl` is set. Returns its height.
float Layout(ImDrawList* dl, Panel& p, float unit, float centre_x, float top, float width)
{
  const float pad = PAD * unit;
  const float inner = width - 2 * pad;
  float y = top + pad;
  if (dl)
    Kit::Title(dl, ImVec2(centre_x, y), unit, TITLE, TITLE_SIZE, Kit::Align::Centre);
  y += Kit::Measure(Kit::TitleLook(unit, TITLE_SIZE), TITLE).y + GAP * unit;

  const Kit::TextLook text = Kit::LabelLook(unit, TEXT_SIZE);
  const float line = Kit::Measure(text, "Ag").y;
  for (const std::string& part : Kit::Wrap(text, LineOf(p), inner))
  {
    if (dl)
      Kit::Label(dl, ImVec2(centre_x, y), unit, part, TEXT_SIZE, Kit::Align::Centre,
                 IM_COL32(235, 235, 240, 255));
    y += line;
  }
  y += GAP * unit;

  // One button per row, the first one the main choice; the focused one is gold.
  const auto buttons = Buttons(p.on);
  for (int i = 0; i < 2; ++i)
  {
    const ImVec2 size = ButtonSize(unit, buttons[i]);
    if (dl)
    {
      const bool focused = i == p.focus;
      const Kit::Box box =
          Kit::LabelPlate(dl, ImVec2(centre_x - size.x / 2, y), unit, buttons[i], BUTTON_SIZE,
                          Kit::Align::Left, focused ? Kit::Tone::Gold : Kit::Tone::Blue);
      switch (DialogInput::PointerOn(box.min.x, box.min.y, box.max.x, box.max.y))
      {
      case DialogInput::Pointer::Click:
        p.clicked = i;
        break;
      case DialogInput::Pointer::Hover:
        p.hovered = i;
        break;
      case DialogInput::Pointer::None:
        break;
      }
      if (focused)
        dl->AddRect(ImVec2(box.min.x - 0.4f * unit, box.min.y - 0.4f * unit),
                    ImVec2(box.max.x + 0.4f * unit, box.max.y + 0.4f * unit), Kit::Accent(), unit,
                    0, 0.3f * unit);
    }
    y += size.y + GAP * unit;
  }
  for (const std::string& part : Kit::Wrap(text, BrawlOnlineSignIn::Hint(TextEntry::KeyboardSeen()),
                                           inner))
  {
    if (dl)
      Kit::Label(dl, ImVec2(centre_x, y), unit, part, TEXT_SIZE, Kit::Align::Centre,
                 IM_COL32(200, 202, 212, 255));
    y += line;
  }
  return y + pad - top;
}

// Closes `p` if it is still the open panel and hands its choice over. Video thread.
void Finish(const std::shared_ptr<Panel>& p, Choice choice)
{
  {
    std::lock_guard lock(s_lock);
    if (s_panel != p)
      return;
    s_panel.reset();
  }
  TextEntry::SetCapturing(false);
  if (p->done)
    std::exchange(p->done, {})(choice);
}
}  // namespace

bool Open(bool on, Done done)
{
  if (BrawlOnlineSignIn::OnlineActive())
    return false;
  auto panel = std::make_shared<Panel>();
  panel->on = on;
  panel->done = std::move(done);
  {
    std::lock_guard lock(s_lock);
    s_panel = std::move(panel);
  }
  TextEntry::SetCapturing(true);
  return true;
}

bool IsOpen()
{
  std::lock_guard lock(s_lock);
  return s_panel != nullptr;
}

void Draw()
{
  std::shared_ptr<Panel> p;
  {
    std::lock_guard lock(s_lock);
    p = s_panel;
  }
  if (!p)
    return;
  // Online play started under the panel: close it at once (neutral pads would reach the match).
  if (BrawlOnlineSignIn::OnlineActive())
  {
    Finish(p, Choice::Closed);
    return;
  }
  if (p->on && p->timing && Clock::now() - p->opened >= ON_TIMEOUT)
  {
    Finish(p, Choice::Continue);
    return;
  }
  for (const TextEntry::Event& event : TextEntry::Drain())
  {
    // A click outside the panel while the page's menu is open (TextEntry::PressOutside) closes
    // only the page's menu: this question waits for an answer.
    if (event.outside)
      continue;
    if (event.key == Key::Escape)
    {
      // B never turns anything on or off.
      Finish(p, p->on ? Choice::Continue : Choice::NotNow);
      return;
    }
    if (event.key == Key::Enter)
    {
      Finish(p, ChoiceOf(p->on, p->focus));
      return;
    }
    if (event.key == Key::Tab || event.key == Key::Up || event.key == Key::Down ||
        event.key == Key::Left || event.key == Key::Right)
    {
      p->focus = 1 - p->focus;
      // A move means the player is choosing: no timeout under them.
      p->timing = false;
    }
  }

  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float unit = OverlayUnit(display.y);
  if (unit <= 0 || !(display.x >= 1))
    return;
  const float width = std::min(display.x - 4 * unit, PANEL_MAX_WIDTH * unit);
  const float centre_x = display.x / 2;
  const float height = Layout(nullptr, *p, unit, centre_x, 0, width);
  const float top = std::max(0.0f, (display.y - height) / 2);

  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(display);
  constexpr ImGuiWindowFlags FLAGS = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoScrollWithMouse;
  if (ImGui::Begin("##orca-brawl-online-opt-in", nullptr, FLAGS))
  {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 150));
    Kit::Plate(dl, ImVec2(centre_x - width / 2, top), ImVec2(centre_x + width / 2, top + height),
               unit, Kit::Tone::Panel);
    p->clicked = -1;
    p->hovered = -1;
    Layout(dl, *p, unit, centre_x, top, width);
  }
  ImGui::End();
  TextEntry::SetFormRect(centre_x - width / 2, top, centre_x + width / 2, top + height);

  if (const int clicked = std::exchange(p->clicked, -1); clicked == 0 || clicked == 1)
  {
    Finish(p, ChoiceOf(p->on, clicked));
    return;
  }
  // The pointer moving onto a button takes the focus there, as the D-pad would: the player is
  // choosing, so the timeout stops too.
  if (const int hovered = std::exchange(p->hovered, -1);
      (hovered == 0 || hovered == 1) && hovered != p->focus)
  {
    p->focus = hovered;
    p->timing = false;
  }
}
}  // namespace Orca::UX::BrawlOnlineOptIn
