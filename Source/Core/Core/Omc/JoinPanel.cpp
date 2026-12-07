// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/JoinPanel.h"

#include <algorithm>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <imgui.h>

#include "Core/Omc/LocalPad.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/Overlay.h"
#include "Core/Orca/UX/TextEntry.h"
#include "omc/udp.h"

namespace Omc::JoinPanel
{
namespace
{
namespace Kit = Orca::UX::Kit;
namespace TextEntry = Orca::UX::TextEntry;
using TextEntry::Key;

// In overlay units.
constexpr float WIDTH = 70, PAD = 3, GAP = 1.6f;
constexpr std::size_t CODE_LINE = 28;  // letters that fit across the panel
constexpr float TITLE_SIZE = 5, TEXT_SIZE = 2.8f, CODE_SIZE = 3.2f, FIELD_HEIGHT = 5.4f;

enum class Page
{
  Closed,
  Ask,
  Wait,
};
enum class Item
{
  Find,
  Host,
  Code,  // the field
  Paste,
  Join,
  SignOut,
  Offline,
  Copy,
  Cancel,
};

struct State
{
  Page page = Page::Closed;
  std::string message;
  std::string code;
  std::string close;  // what Item::Offline says
  bool signed_in = false;  // filled in by Draw
  Answer answer;
};
std::mutex s_lock;
State s_state;  // guarded by s_lock
bool s_used = false;  // the same

// The video thread's own.
Page s_shown = Page::Closed;
TextEntry::Field<OMC_CODE> s_field;
std::size_t s_focus = 0;
bool s_focus_changed = true;
bool s_copied = false;

void Show(Page page, std::string message, std::string code, std::string close = {})
{
  {
    std::lock_guard lock(s_lock);
    s_used = true;
    s_state = {page, std::move(message), std::move(code), std::move(close), {}};
  }
  TextEntry::SetCapturing(page != Page::Closed);
}

std::vector<std::vector<Item>> RowsOf(const State& state)
{
  if (state.page == Page::Ask)
  {
    // A copy the YouGame app started can't be reached from other computers, so codes don't work there.
    if (YouGame::StartedByApp())
      return {{Item::Find}, {Item::Offline}};
    const std::vector<Item> last =
        state.signed_in ? std::vector{Item::SignOut, Item::Offline} : std::vector{Item::Offline};
    if (YouGame::Started())
      return {{Item::Find}, {Item::Host}, {Item::Code}, {Item::Paste, Item::Join}, last};
    return {{Item::Host}, {Item::Code}, {Item::Paste, Item::Join}, {Item::Offline}};
  }
  if (state.code.empty())
    return {{Item::Cancel}};
  return {{Item::Copy, Item::Cancel}};
}

std::string_view LabelOf(Item item, const State& state)
{
  switch (item)
  {
  case Item::Find:
    return "Find a match";
  case Item::Host:
    return "Host";
  case Item::Code:
    return "Join code";
  case Item::Paste:
    return "Paste";
  case Item::Join:
    return "Join";
  case Item::SignOut:
    return "Sign out";
  case Item::Offline:
    return state.close;
  case Item::Copy:
    return s_copied ? "Copied" : "Copy";
  case Item::Cancel:
    return "Cancel";
  }
  return "";
}

void Choose(Choice choice, std::string code = {})
{
  std::lock_guard lock(s_lock);
  s_state.answer = {choice, std::move(code)};
}

// The clipboard is touched here only: a press of Copy or Paste.
void Press(Item item, const State& state)
{
  switch (item)
  {
  case Item::Find:
    Choose(Choice::Find);
    break;
  case Item::Host:
    Choose(Choice::Host);
    break;
  case Item::Paste:
    if (const char* text = ImGui::GetClipboardText())
    {
      std::string_view code = text;
      code.remove_prefix(std::min(code.find_first_not_of(" \t\r\n"), code.size()));
      s_field.Set(code.substr(0, code.find_first_of(" \t\r\n")));
      TextEntry::ForgetImGuiText();
    }
    break;
  case Item::Code:
  case Item::Join:
    if (s_field.Length() > 0)
      Choose(Choice::Join, std::string(s_field.View()));
    break;
  case Item::SignOut:
    Choose(Choice::SignOut);
    break;
  case Item::Offline:
    Choose(Choice::Offline);
    break;
  case Item::Copy:
    ImGui::SetClipboardText(state.code.c_str());
    s_copied = true;
    break;
  case Item::Cancel:
    Choose(Choice::Cancel);
    break;
  }
}

// From `top` down, drawn when `dl` is set. Returns the height; `clicked`: the item under a click.
float Layout(ImDrawList* dl, const State& state, bool no_controller, float unit, float centre,
             float top, float width, std::optional<std::size_t>* clicked)
{
  const float inner = width - 2 * PAD * unit;
  float y = top + PAD * unit;
  const auto line = [&](std::string_view words, float size) {
    const Kit::TextLook look = Kit::LabelLook(unit, size);
    for (const std::string& part : Kit::Wrap(look, words, inner))
    {
      if (dl)
        Kit::Label(dl, ImVec2(centre, y), unit, part, size, Kit::Align::Centre);
      y += Kit::Measure(look, part).y;
    }
    y += GAP * unit;
  };
  const auto click = [&](ImVec2 min, ImVec2 max, std::size_t item) {
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseHoveringRect(min, max))
      *clicked = item;
  };

  const std::string_view title = YouGame::Started() ? "Play online" : "Play by Join Code";
  if (dl)
    Kit::Title(dl, ImVec2(centre, y), unit, title, TITLE_SIZE, Kit::Align::Centre);
  y += Kit::Measure(Kit::TitleLook(unit, TITLE_SIZE), title).y + GAP * unit;
  if (!state.message.empty())
    line(state.message, TEXT_SIZE);
  if (no_controller)
    line("No controller found. Wii Remotes don't work here", TEXT_SIZE);
  if (!state.code.empty())
  {
    line("Send this code to the other player", TEXT_SIZE);
    const std::size_t lines = (state.code.size() + CODE_LINE - 1) / CODE_LINE;
    const std::size_t length = (state.code.size() + lines - 1) / lines;
    for (std::size_t at = 0; at < state.code.size(); at += length)
      line(std::string_view(state.code).substr(at, length), CODE_SIZE);
    line("Waiting for them to join", TEXT_SIZE);
  }

  std::size_t item = 0;
  for (const std::vector<Item>& row : RowsOf(state))
  {
    float height = 0;
    if (row.front() == Item::Code)
    {
      height = FIELD_HEIGHT * unit;
      const ImVec2 min(centre - inner / 2, y), max(centre + inner / 2, y + height);
      if (dl)
      {
        const bool focused = item == s_focus;
        dl->AddRectFilled(min, max, IM_COL32(8, 10, 18, 235), 0.8f * unit);
        dl->AddRect(min, max, focused ? Kit::Accent() : IM_COL32(255, 255, 255, 90), 0.8f * unit, 0,
                    0.3f * unit);
        if (s_field.Length() == 0 && !focused)
          Kit::Label(dl, ImVec2(centre, y + height * 0.2f), unit, LabelOf(Item::Code, state),
                     TEXT_SIZE, Kit::Align::Centre, IM_COL32(200, 202, 212, 255));
        const ImGuiStyle& style = ImGui::GetStyle();
        ImGui::PushFont(nullptr, height * 0.5f /
                                     std::max(0.01f, style.FontScaleMain * style.FontScaleDpi));
        const bool active = TextEntry::Input("##omc-code", s_field.text, sizeof(s_field.text), min.x,
                                             y, inner, height, false, focused && s_focus_changed);
        ImGui::PopFont();
        if (focused)
          s_focus_changed = !active;
        click(min, max, item);
      }
      ++item;
    }
    else
    {
      const auto size = [&](Item i) {
        const ImVec2 text = Kit::Measure(Kit::LabelLook(unit, TEXT_SIZE), LabelOf(i, state));
        return ImVec2(text.x + 2.8f * unit, text.y + 1.1f * unit);
      };
      float x = -GAP * unit;
      for (const Item i : row)
        x += size(i).x + GAP * unit;
      x = centre - x / 2;
      for (const Item i : row)
      {
        if (dl)
        {
          const Kit::Box box =
              Kit::LabelPlate(dl, ImVec2(x, y), unit, LabelOf(i, state), TEXT_SIZE, Kit::Align::Left,
                              item == s_focus ? Kit::Tone::Gold : Kit::Tone::Blue);
          click(box.min, box.max, item);
        }
        x += size(i).x + GAP * unit;
        height = size(i).y;
        ++item;
      }
    }
    y += height + GAP * unit;
  }
  return y - top + (PAD - GAP) * unit;
}
}  // namespace

void Ask(std::string message, std::string close)
{
  Show(Page::Ask, std::move(message), {}, std::move(close));
}

void Wait(std::string code, std::string status)
{
  if (!code.empty())
    status.clear();
  Show(Page::Wait, std::move(status), std::move(code));
}

void Close()
{
  Show(Page::Closed, {}, {});
}

bool Reopen()
{
  std::lock_guard lock(s_lock);
  if (!s_used)
    return false;
  s_state.answer = {Choice::Open, {}};
  return true;
}

Answer Take()
{
  std::lock_guard lock(s_lock);
  return std::exchange(s_state.answer, {});
}

void Draw()
{
  State state;
  {
    std::lock_guard lock(s_lock);
    state = s_state;
  }
  state.signed_in = YouGame::CanSignOut();
  if (std::exchange(s_shown, state.page) != state.page)
  {
    s_focus = 0;
    s_focus_changed = true;
    s_copied = false;
    if (state.page != Page::Ask)
      TextEntry::ForgetImGuiText();
  }
  if (state.page == Page::Closed)
    return;

  std::vector<Item> items;
  for (const std::vector<Item>& row : RowsOf(state))
    items.insert(items.end(), row.begin(), row.end());
  s_focus = std::min(s_focus, items.size() - 1);
  const auto focus = [&](std::size_t item) {
    s_focus_changed = s_focus_changed || item != s_focus;
    s_focus = item;
  };
  for (const TextEntry::Event& event : TextEntry::Drain())
  {
    const bool typing = items[s_focus] == Item::Code;
    if (event.key == Key::Escape)
      Press(items.back(), state);
    else if (event.key == Key::Enter)
      Press(items[s_focus], state);
    else if (event.key == Key::Up || (event.key == Key::Tab && event.shift) ||
             (event.key == Key::Left && !typing))
      focus((s_focus + items.size() - 1) % items.size());
    else if (event.key == Key::Down || event.key == Key::Tab || (event.key == Key::Right && !typing))
      focus((s_focus + 1) % items.size());
    else if (typing)
      TextEntry::FeedImGui(event);
  }

  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float unit = Orca::UX::OverlayUnit(display.y);
  if (unit <= 0 || display.x < 1)
    return;
  const float width = std::min(display.x - 4 * unit, WIDTH * unit);
  const float centre = display.x / 2;
  std::optional<std::size_t> clicked;
  const bool no_controller = !HasController();
  const float height = Layout(nullptr, state, no_controller, unit, centre, 0, width, &clicked);
  const float top = std::max(0.0f, (display.y - height) / 2);
  const ImVec2 min(centre - width / 2, top), max(centre + width / 2, top + height);

  if (s_focus_changed && items[s_focus] == Item::Code)
  {
    ImGui::SetNextWindowFocus();
  }
  else if (s_focus_changed)
  {
    ImGui::SetWindowFocus(nullptr);
    s_focus_changed = false;
  }
  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(display);
  constexpr ImGuiWindowFlags FLAGS = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoScrollWithMouse;
  if (ImGui::Begin("##omc-join", nullptr, FLAGS))
  {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 150));
    Kit::Plate(dl, min, max, unit, Kit::Tone::Panel);
    Layout(dl, state, no_controller, unit, centre, top, width, &clicked);
  }
  ImGui::End();
  TextEntry::SetFormRect(min.x, min.y, max.x, max.y);
  if (clicked)
  {
    focus(*clicked);
    if (items[*clicked] != Item::Code)
      Press(items[*clicked], state);
  }
}
}  // namespace Omc::JoinPanel
