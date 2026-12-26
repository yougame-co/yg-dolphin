// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/JoinPanel.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "Common/Logging/Log.h"

#include "Core/Omc/CodeMenu.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/ModeMenu.h"
#include "Core/Omc/Peers.h"
#include "Core/Omc/RoomCodes.h"
#include "Core/Omc/SetMenu.h"
#include "Core/Omc/TeamRoomPanel.h"
#include "Core/Omc/YouGameMatch.h"
#include "Core/Orca/Games/Brawl/OnlineMenu.h"
#include "Core/Orca/UX/DialogInput.h"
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
  Modes,
  Code,
  Ranked,
  Ask,
  Wait,
};
enum class Item
{
  Retry,
  Leave,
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
  bool connected = false;  // opens on Item::Offline, the last item
  bool retry = false;      // Item::Retry first, where it opens
  bool lobby = false;      // the app's lobby: Item::Leave where Item::Find would be
  bool signed_in = false;  // filled in by Draw
  Answer answer;
  // When Show put this page up: one that opens by itself takes no confirm press in its first second.
  std::chrono::steady_clock::time_point shown;
  bool from_game = false;
  bool typing = false;
  bool by_app = false;  // filled in by Draw
  std::vector<Seat> seats;
  ModeMenu modes;
  bool doubles = false;
  CodeMenu field;
  OnlineMode mode = OnlineMode::Unranked;
  std::string host;
  std::string elapsed;
  std::string version_notice;
  std::string new_version;  // filled in by Draw
  bool pending_set = false;
  bool over = false;  // AskOver
  std::chrono::steady_clock::time_point quiet_until;  // Page::Code takes no input before (OfferCup)
};
std::mutex s_lock;
State s_state;  // guarded by s_lock
bool s_used = false;  // the same
// The last tournament code the app sent or a player used, until its match is confirmed. The same
// lock. In memory only: never written to disk or the log.
std::string s_cup_code;
SetTurn s_turn;
std::optional<Seat> s_team_port;
std::vector<Seat> s_team_lineup;
std::string s_team_stage;
std::string_view s_search_hint;
// On every search page until then, whatever the search says meanwhile.
std::string s_new_version;
std::chrono::steady_clock::time_point s_new_version_until;
constexpr auto NEW_VERSION_SHOWN = std::chrono::seconds(30);
constexpr std::chrono::milliseconds CONFIRM_DELAY{1000};
std::string s_opponent;
std::chrono::steady_clock::time_point s_disconnected_until;
struct StageLine
{
  std::string them;
  u32 seconds = 0;
  std::chrono::steady_clock::time_point until;
};
StageLine s_stage_line;

// The video thread's own.
Page s_shown = Page::Closed;
std::chrono::steady_clock::time_point s_shown_at;
TextEntry::Field<OMC_CODE> s_field;
std::size_t s_focus = 0;
bool s_focus_changed = true;
bool s_copied = false;
// The page just opened: a pad's direction moves the focus only once it is a new push from the centre.
bool s_await_centre = true;
bool s_told_spent = false;  // on this page
SetMenu s_set_menu;

// With s_lock held. Empty: nothing to say on this page.
std::string NewVersionLine()
{
  return s_state.page == Page::Wait && std::chrono::steady_clock::now() < s_new_version_until ?
             s_new_version :
             std::string();
}

// `pad_to_game`: TextEntry::SetPadToGame, for a waiting page with only Cancel (Wait).
void Show(Page page, std::string message, std::string code, std::string close = {},
          bool connected = false, bool retry = false, bool lobby = false, bool pad_to_game = false,
          std::vector<Seat> seats = {}, bool doubles = false)
{
  pad_to_game = pad_to_game && page == Page::Wait && code.empty() && !lobby;
  {
    std::lock_guard lock(s_lock);
    s_used = true;
    // A status update for this search must not drop a Cancel waiting for Live to read it, nor
    // restart the second before a pad press counts.
    if (s_state.page == Page::Wait && s_state.code.empty() && !s_state.lobby &&
        page == Page::Wait && code.empty() && !lobby)
    {
      s_state.doubles = doubles || (seats.empty() && s_state.doubles);
      s_state.message = s_state.doubles && message == "Looking for an opponent..." ?
                            "Looking for players..." : std::move(message);
      s_state.version_notice.clear();
      s_state.seats = std::move(seats);
      if (!s_state.seats.empty())
      {
        s_state.from_game = false;  // The roster has replaced the in-game search.
        if (doubles)
          s_state.mode = OnlineMode::Teams;  // A typed join no longer waits for a 1v1 guest.
      }
      if (!s_state.from_game)
        TextEntry::SetPadToGame(pad_to_game);
      return;
    }
    // Before the new page can be drawn: no press still queued for the old one reaches it.
    TextEntry::ChangePage();
    if (page != Page::Wait)
      s_new_version.clear();
    s_state = {page,  std::move(message), std::move(code), std::move(close), connected, retry,
               lobby, {},                 {},              std::chrono::steady_clock::now()};
    s_state.seats = std::move(seats);
    s_state.doubles = doubles;
  }
  TextEntry::SetCapturing(page != Page::Closed, true);
  TextEntry::SetPadToGame(pad_to_game);
  TextEntry::SetTyping(false);  // A new page opens on a button.
}

std::vector<std::vector<Item>> AskRows(const State& state)
{
  // Copies started by the app can't be reached by join code.
  if (state.by_app)
    return {{state.lobby ? Item::Leave : Item::Find}, {Item::Offline}};
  const std::vector<Item> last =
      state.signed_in ? std::vector{Item::SignOut, Item::Offline} : std::vector{Item::Offline};
  if (YouGame::Started())
    return {{Item::Find}, {Item::Host}, {Item::Code}, {Item::Paste, Item::Join}, last};
  return {{Item::Host}, {Item::Code}, {Item::Paste, Item::Join}, {Item::Offline}};
}

std::vector<std::vector<Item>> RowsOf(const State& state)
{
  if (state.page == Page::Ask)
  {
    auto rows = AskRows(state);
    if (state.retry)
      rows.insert(rows.begin(), {Item::Retry});
    if (state.connected && !state.lobby)
      rows.insert(rows.end() - 1, {Item::Leave});  // Keep playing stays last for Escape and B.
    return rows;
  }
  if (state.lobby)
    return {{Item::Leave}};
  if (state.code.empty())
    return {{Item::Cancel}};
  return {{Item::Copy, Item::Cancel}};
}

std::string_view LabelOf(Item item, const State& state)
{
  switch (item)
  {
  case Item::Retry:
    return "Try again";
  case Item::Leave:
    return "Leave";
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
    return state.pending_set || state.mode == OnlineMode::Room ? "Back" : "Cancel";
  }
  return "";
}

// On the page `shown`: one that Live has just replaced takes no choice any more.
void Choose(Choice choice, std::chrono::steady_clock::time_point shown, std::string code = {})
{
  std::lock_guard lock(s_lock);
  if (s_state.shown != shown)
    return;
  s_state.answer = {.choice = choice,
                    .code = std::move(code),
                    .from_game = s_state.from_game,
                    .over = s_state.over};
}

// The clipboard is touched here only: a press of Copy or Paste.
void Press(Item item, const State& state)
{
  switch (item)
  {
  case Item::Retry:
    Choose(Choice::Retry, state.shown);
    break;
  case Item::Leave:
    Choose(state.lobby ? Choice::Lobby : Choice::Leave, state.shown);
    break;
  case Item::Find:
    Choose(Choice::Find, state.shown);
    break;
  case Item::Host:
    Choose(Choice::Host, state.shown);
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
      Choose(Choice::Join, state.shown, std::string(s_field.View()));
    break;
  case Item::SignOut:
    Choose(Choice::SignOut, state.shown);
    break;
  case Item::Offline:
    Choose(Choice::Offline, state.shown);
    break;
  case Item::Copy:
    ImGui::SetClipboardText(state.code.c_str());
    s_copied = true;
    break;
  case Item::Cancel:
    Choose(Choice::Cancel, state.shown);
    break;
  }
}

// From `top` down, drawn when `dl` is set. Returns the height; `clicked`: the item under a click,
// `hovered`: the one the pointer moved onto (UX/DialogInput.h PointerOn).
float Layout(ImDrawList* dl, const State& state, bool no_controller, float unit, float centre,
             float top, float width, std::optional<std::size_t>* clicked,
             std::optional<std::size_t>* hovered)
{
  const float inner = width - 2 * PAD * unit;
  float y = top + PAD * unit;
  const auto line = [&](std::string_view words, float size) {
    const Kit::TextLook look = Kit::LabelLook(unit, size);
    for (const std::string& part : Kit::Wrap(look, words, inner))
    {
      // A page address is one word: smaller when it is wider than the panel.
      const ImVec2 box = Kit::Measure(look, part);
      if (dl)
        Kit::Label(dl, ImVec2(centre, y), unit, part, box.x > inner ? size * inner / box.x : size,
                   Kit::Align::Centre);
      y += box.y;
    }
    y += GAP * unit;
  };
  const auto click = [&](ImVec2 min, ImVec2 max, std::size_t item) {
    using Orca::UX::DialogInput::Pointer;
    switch (Orca::UX::DialogInput::PointerOn(min.x, min.y, max.x, max.y))
    {
    case Pointer::Click:
      *clicked = item;
      break;
    case Pointer::Hover:
      *hovered = item;
      break;
    case Pointer::None:
      break;
    }
  };

  const std::string_view title = state.mode == OnlineMode::Cup ? "TOURNAMENT" :
                                 state.mode == OnlineMode::Direct ? "DIRECT 1V1" :
                                 state.mode == OnlineMode::Room ? "ROOM" :
                                 state.doubles ? "2V2" :
                                 YouGame::Started() ? "Play online" : "Play by Join Code";
  if (dl)
    Kit::Title(dl, ImVec2(centre, y), unit, title, TITLE_SIZE, Kit::Align::Centre);
  y += Kit::Measure(Kit::TitleLook(unit, TITLE_SIZE), title).y + GAP * unit;
  if (state.mode == OnlineMode::Room)
  {
    if (!state.field.text.empty())
      line(state.field.text, 7);
    if (!state.host.empty())
      line("Host: " + state.host, TEXT_SIZE);
    line("Waiting for a player", TEXT_SIZE);
  }
  else if (state.mode == OnlineMode::Direct)
    line("Searching for " + state.field.text, TEXT_SIZE);
  else if (!state.message.empty())
    line(state.message, TEXT_SIZE);
  if (!state.elapsed.empty())
    line(state.elapsed, TEXT_SIZE);
  if (!state.version_notice.empty())
    line(state.version_notice, TEXT_SIZE);
  if (!state.new_version.empty())
    line(state.new_version, TEXT_SIZE);
  for (const Seat& seat : state.seats)
  {
    if (dl)
    {
      if (state.doubles)
      {
        const float left = centre - inner / 2, right = centre + inner / 2;
        Kit::Plate(dl, {left, y}, {right, y + FIELD_HEIGHT * unit}, unit, Kit::PortTone(seat.colour));
        const float text_y = y + 1.2f * unit;
        const auto label = fmt::format("P{}  {}{}", seat.port + 1, seat.colour ? "Blue" : "Red",
                                       seat.local ? "  You" : "");
        Kit::Label(dl, {left + unit, text_y}, unit, label, TEXT_SIZE);
        dl->PushClipRect({left + inner * 0.34f, y}, {right - inner * 0.2f, y + FIELD_HEIGHT * unit}, true);
        Kit::Label(dl, {left + inner * 0.35f, text_y}, unit, seat.name, TEXT_SIZE);
        dl->PopClipRect();
        if (seat.ready)
          Kit::Label(dl, {right - unit, text_y}, unit, "Ready", TEXT_SIZE, Kit::Align::Right);
        y += (FIELD_HEIGHT + GAP) * unit;
        continue;
      }
      const std::string label = "P" + std::to_string(seat.port + 1) + (seat.local ? " (you)" : "");
      Kit::LabelPlate(dl, ImVec2(centre - inner * 0.4f, y), unit, label, TEXT_SIZE,
                      Kit::Align::Left, Kit::PortTone(seat.colour));
      Kit::Label(dl, ImVec2(centre + inner * 0.4f, y), unit, seat.ready ? "Ready" : "Waiting",
                 TEXT_SIZE, Kit::Align::Right);
    }
    y += (FIELD_HEIGHT + GAP) * unit;
  }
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

// PointerOn clips to the current ImGui window. Give host menus the whole game picture.
struct MenuWindow
{
  MenuWindow()
  {
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::Begin("##omc-modes", nullptr, ImGuiWindowFlags_NoDecoration |
                 ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse);
  }
  ~MenuWindow() { ImGui::End(); }
};

void DrawRanked(const SetTurn& turn, const std::string& opponent, bool captured, bool reset)
{
  using Kind = SetTurn::Kind;
  using namespace Orca::UX::DialogInput;
  const bool ping = turn.kind == Kind::Ping;
  const bool choosing = turn.mine && (ping || SetMenu::StageChoice(turn.kind));
  if (reset)
    s_set_menu.Reset(turn);
  const auto choose = [&](int index) {
    if (!SetMenu::Available(turn, index))
      return;
    if (ping)
      AnswerSetPing(index == 0);
    else
      ChooseSetStage(turn.stages[index]);
    TextEntry::ChangePage();
  };
  if (captured)
  {
    for (const auto& event : TextEntry::Drain())
    {
      if (!choosing || event.spent || (event.pad && !event.pad_released))
        continue;
      if (event.key == Key::Enter || (event.point == U' ' && event.space_press))
      {
        choose(s_set_menu.cursor);
        break;
      }
      if (event.key == Key::Escape && ping)
      {
        choose(1);
        break;
      }
      if (event.pad && !event.from_centre)
        continue;
      if (event.key == Key::Left || event.key == Key::Up || (event.key == Key::Tab && event.shift))
        s_set_menu.Move(turn, -1);
      else if (event.key == Key::Right || event.key == Key::Down || event.key == Key::Tab)
        s_set_menu.Move(turn, 1);
    }
  }
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float u = std::min(Orca::UX::OverlayUnit(display.y), display.x / 130);
  if (u <= 0)
    return;
  const auto pt = [&](float x, float y) { return ImVec2(display.x / 2 + x * u, y * u); };
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  if (turn.kind == Kind::Disconnected)
  {
    Kit::LabelPlate(dl, pt(0, 43), u, "DISCONNECTED", 6, Kit::Align::Centre, Kit::Tone::Red);
    return;
  }
  const std::string score = SetMenu::Score(turn);
  const std::string wait = fmt::format("Waiting for {} ({})", opponent, turn.seconds);
  if (!captured)
  {
    const auto line = turn.mine ? fmt::format("START to lock your fighter ({})", turn.seconds) : wait;
    Kit::LabelPlate(dl, pt(0, 1), u, score + "     " + line, 2.8f, Kit::Align::Centre,
                    Kit::Tone::Panel);
    return;
  }
  const MenuWindow window;
  TextEntry::SetFormRect(0, 0, display.x, display.y);
  dl->AddRectFilled({0, 0}, display, IM_COL32(4, 10, 24, 202));
  Kit::Plate(dl, pt(-62, 10), pt(62, 90), u, Kit::Tone::Panel);
  Kit::Title(dl, pt(0, 15), u, score, 5, Kit::Align::Centre);
  std::string title = wait;
  if (ping && choosing)
    title = fmt::format("Play at {} ms? ({})", turn.ping_ms, turn.seconds);
  else if (turn.kind == Kind::Done)
    title = StageLabel(turn.stage);
  else if (choosing)
  {
    const char* verb = turn.kind == Kind::Strike ? "Strike" : turn.kind == Kind::Ban ? "Ban" : "Pick";
    title = fmt::format("{} {} {} ({})", verb, turn.left, turn.left == 1 ? "stage" : "stages",
                        turn.seconds);
  }
  Kit::Label(dl, pt(0, 26), u, title, 3.7f, Kit::Align::Centre);
  if (turn.kind == Kind::Fighter || (ping && !choosing))
  {
    Kit::Title(dl, pt(0, 48), u, ping ? "Checking connection" : "Locked in", 5, Kit::Align::Centre);
    return;
  }
  for (int i = 0; i < SetMenu::Count(turn); ++i)
  {
    const float x = ping ? -20.f + i * 40 : (i % 3 - 1) * 39.f;
    const float y = ping ? 52.f : 41.f + (i / 3) * 16;
    const auto min = pt(x - 18.5f, y - 7), max = pt(x + 18.5f, y + 7);
    const bool available = SetMenu::Available(turn, i);
    const bool struck = !ping && (turn.struck & (1u << i));
    const auto pointer = PointerOn(min.x, min.y, max.x, max.y);
    if (available && pointer != Pointer::None)
      s_set_menu.cursor = i;
    if (available && pointer == Pointer::Click)
      choose(i);
    const bool focus = available && s_set_menu.cursor == i;
    const bool selected = !ping && turn.stage == turn.stages[i];
    Kit::Plate(dl, min, max, u, selected || focus ? Kit::Tone::Gold :
                               (turn.allowed & (1u << i)) || ping ? Kit::Tone::Blue : Kit::Tone::Grey);
    const std::string_view label = ping ? std::string_view(i == 0 ? "Play" : "Cancel") :
                                         StageLabel(turn.stages[i]);
    Kit::Label(dl, pt(x, y - 1.6f), u, label, 3.2f, Kit::Align::Centre);
    if (struck)
      dl->AddLine(pt(x - 16, y + 4), pt(x + 16, y - 4), IM_COL32(245, 76, 65, 255), 0.8f * u);
  }
}

// In the header's free part, right of STAGE SELECT and left of the stocks: clear of BACK, the app's
// button, and the highlighted stage's picture below. Fractions of a 1920x1080 Project+ picture, whose
// free part is x 0.41-0.69 down to y 0.133, where that picture starts.
void DrawStagePick(const StageLine& line)
{
  const auto picture = Orca::UX::GamePicture();
  const float u = Orca::UX::OverlayUnit(picture.h);
  if (u <= 0 || !(picture.w >= 1))
    return;
  constexpr float CENTRE = 0.55f, WIDTH_MAX = 0.25f, TOP = 0.02f, PAD_X = 1.6f, PAD_Y = 0.6f;
  const std::string title = fmt::format("Pick a stage ({})", line.seconds);
  const std::string note = line.them + " is waiting";
  // The size, smaller where the text would leave the gap (a long name, a 4:3 window).
  const auto fit = [&](const auto& look, std::string_view text, float size) {
    const float room = WIDTH_MAX * picture.w - 2 * PAD_X * u;
    const float width = Kit::Measure(look(u, size), text).x;
    return width > room ? size * room / width : size;
  };
  const float title_size = fit(Kit::TitleLook, title, 5.2f);
  const float note_size = fit(Kit::LabelLook, note, 3.2f);
  const auto title_box = Kit::Measure(Kit::TitleLook(u, title_size), title);
  const auto note_box = Kit::Measure(Kit::LabelLook(u, note_size), note);
  const float half = std::max(title_box.x, note_box.x) / 2 + PAD_X * u;
  const float x = picture.x + CENTRE * picture.w, y = picture.y + TOP * picture.h;
  auto* dl = ImGui::GetForegroundDrawList();
  Kit::Plate(dl, {x - half, y}, {x + half, y + title_box.y + note_box.y + 2 * PAD_Y * u}, u,
             line.seconds <= 10 ? Kit::Tone::Red : Kit::Tone::Gold);
  Kit::Title(dl, {x, y + PAD_Y * u}, u, title, title_size, Kit::Align::Centre);
  Kit::Label(dl, {x, y + PAD_Y * u + title_box.y}, u, note, note_size, Kit::Align::Centre);
}

Kit::Box BackButton(ImDrawList* dl, ImVec2 at, float u, bool focused = false,
                    std::string_view button = "B")
{
  const ImVec2 end(at.x + 16 * u, at.y + 5.5f * u);
  Kit::Plate(dl, at, end, u, focused ? Kit::Tone::Gold : Kit::Tone::Blue);
  Kit::Guide(dl, end.x - 1.5f * u, (at.y + end.y) / 2, u,
             {{std::string(button), "Back"}}, 1, 13 * u);
  return {at, end};
}

// One centred line that stays inside the panel, smaller when it is long.
void PanelLine(ImDrawList* dl, ImVec2 at, float u, std::string_view text)
{
  const float width = Kit::Measure(Kit::LabelLook(u, 3), text).x;
  const float size = width > 112 * u ? 3 * 112 * u / width : 3;
  Kit::Label(dl, at, u, text, size, Kit::Align::Centre);
}

// Render in the game's font and palette, entirely outside emulated memory.
Key DrawButtons(ModeMenu& menu, std::string_view message)
{
  using namespace Orca::UX::DialogInput;
  const ImVec2 display = ImGui::GetIO().DisplaySize;
  const float u = std::min(Orca::UX::OverlayUnit(display.y), display.x / 124);
  if (u <= 0)
    return Key::NoKey;
  const MenuWindow window;
  ImDrawList* dl = ImGui::GetForegroundDrawList();
  const auto point = [&](float x, float y) {
    return ImVec2(display.x / 2 + x * u, display.y / 2 + y * u);
  };
  dl->AddRectFilled({0, 0}, display, IM_COL32(4, 10, 24, 255));
  Kit::Plate(dl, point(-60, -38), point(60, 38), u, Kit::Tone::Panel);
  Kit::Title(dl, point(0, -34), u, menu.Title(), 6, Kit::Align::Centre);
  const auto back = BackButton(dl, point(-55, -33), u, menu.cursor < 0);
  TextEntry::SetFormRect(point(-60, -38).x, point(-60, -38).y, point(60, 38).x, point(60, 38).y);
  if (PointerOn(back.min.x, back.min.y, back.max.x, back.max.y) == Pointer::Click)
    return Key::Escape;
  for (int i = 0; i < menu.Count(); ++i)
  {
    const ImVec2 min = point(i == 1 ? 1 : -55, i == 2 ? 7 : -22);
    const ImVec2 max = point(i == 0 ? -1 : 55, menu.Count() == 2 ? 28 : i == 2 ? 27 : 5);
    const auto pointer = PointerOn(min.x, min.y, max.x, max.y);
    if (pointer == Pointer::Hover || pointer == Pointer::Click)
      menu.Focus(i);
    if (pointer == Pointer::Click)
      return Key::Enter;
    const bool ready = menu.Ready(i);
    const bool focus = menu.cursor == i;
    Kit::Plate(dl, min, max, u, focus ? Kit::Tone::Gold : ready ? Kit::Tone::Blue : Kit::Tone::Grey);
    const float x = (min.x + max.x) / 2, y = (min.y + max.y) / 2;
    const float size = menu.PickingSize() ? 3.6f : 4.6f;
    Kit::Title(dl, {x, y - (ready ? size / 2 : size) * u}, u, menu.Label(i), size, Kit::Align::Centre);
    if (!ready)
      Kit::Label(dl, {x, y + 1.4f * u}, u, "Not ready yet", 3, Kit::Align::Centre);
    if (focus)
      dl->AddTriangleFilled({min.x - 2 * u, y - 2 * u}, {min.x - 2 * u, y + 2 * u},
                            {min.x + u, y}, IM_COL32_WHITE);
  }
  if (!message.empty() &&
      (message != "Not ready yet" || menu.cursor < 0 || menu.Ready(menu.cursor)))
    PanelLine(dl, point(0, 30), u, message);
  return Key::NoKey;
}

Key DrawKeypad(State& state, const std::string& own)
{
  using namespace Orca::UX::DialogInput;
  auto& field = state.field;
  const auto display = ImGui::GetIO().DisplaySize;
  const float u = std::min(Orca::UX::OverlayUnit(display.y), display.x / 124);
  if (u <= 0)
    return Key::NoKey;
  const MenuWindow window;
  auto* dl = ImGui::GetForegroundDrawList();
  const auto pt = [&](float x, float y) {
    return ImVec2(display.x / 2 + x * u, display.y / 2 + y * u);
  };
  dl->AddRectFilled({0, 0}, display, IM_COL32(4, 10, 24, 255));
  Kit::Plate(dl, pt(-60, -40), pt(60, 40), u, Kit::Tone::Panel);
  TextEntry::SetFormRect(pt(-60, -40).x, pt(-60, -40).y, pt(60, 40).x, pt(60, 40).y);
  const char* title = field.cup ? "MATCH CODE" : field.direct ? "DIRECT 1V1" : "JOIN ROOM";
  Kit::Title(dl, pt(0, -37), u, title, 6, Kit::Align::Centre);
  // On a keyboard B is a letter of the code.
  const auto back = BackButton(dl, pt(-55, -36), u, field.cursor < 0,
                               TextEntry::KeyboardSeen() ? "Esc" : "B");
  if (PointerOn(back.min.x, back.min.y, back.max.x, back.max.y) == Pointer::Click)
    return Key::Escape;
  Kit::Plate(dl, pt(-32, -28), pt(32, -17), u, Kit::Tone::Blue);
  const std::string shown = field.Shown();
  // Twelve wide letters still stay inside the plate.
  const float width = Kit::Measure(Kit::TitleLook(u, 6), shown).x;
  const float size = width > 60 * u ? 6 * 60 * u / width : 6;
  Kit::Title(dl, pt(0, -26), u, shown, size, Kit::Align::Centre);
  if (!state.message.empty())
    PanelLine(dl, pt(0, -16), u, state.message);
  else if (field.direct)
  {
    const auto hint = own.empty() ? std::string(RoomCodes::Words(RoomCodes::OwnStatus())) :
                                    "Your code: " + own;
    Kit::Label(dl, pt(0, -16), u, hint, 3, Kit::Align::Centre);
  }
  for (int i = 0; i <= field.OkKey(); ++i)
  {
    const bool special = i >= field.EraseKey();
    const float x = special ? (i == field.OkKey() ? 16.f : -16.f) : (i % 7 - 3) * 13.f;
    const float y = special ? 31.f : (i / 7) * 9.f - 7.f;
    const float w = special ? 15.f : 6.f;
    const auto min = pt(x - w, y - 4), max = pt(x + w, y + 4);
    const auto pointer = PointerOn(min.x, min.y, max.x, max.y);
    if (pointer != Pointer::None)
      field.cursor = i;
    if (pointer == Pointer::Click)
      return Key::Enter;
    const auto label = special ? std::string_view(i == field.OkKey() ? "OK" : "Delete") :
                                 field.Keys().substr(i, 1);
    Kit::Plate(dl, min, max, u, field.cursor == i ? Kit::Tone::Gold : Kit::Tone::Blue);
    Kit::Label(dl, pt(x, y - 2), u, label, 4, Kit::Align::Centre);
  }
  return Key::NoKey;
}

void DrawCode(State& state)
{
  auto& field = state.field;
  const auto own = field.direct ? YouGame::OwnCode() : std::string();
  Key action = Key::NoKey;
  bool submit = false;
  const auto now = std::chrono::steady_clock::now();
  const bool quiet = now < state.quiet_until;
  for (const auto& event : TextEntry::Drain())
  {
    if (quiet)
    {
      // Repeats of a held key look like new presses: wait until they stop.
      if (!event.pad)
        state.quiet_until = std::max(state.quiet_until, now + TextEntry::SPACE_REPEAT);
      continue;
    }
    if (event.spent || (event.pad && !event.pad_released))
      continue;
    // No code has a space in it, so Space confirms here as in the menu before.
    const bool space = event.point == U' ' && event.space_press &&
                       now - state.shown >= CONFIRM_DELAY;
    const auto key = space ? Key::Enter : event.key;
    if (key == Key::Enter || key == Key::Escape)
    {
      action = key;
      submit = !event.pad && key == Key::Enter;
      break;
    }
    if (event.pad && !event.from_centre)
      continue;
    if (key == Key::Backspace || key == Key::Delete)
    {
      field.Erase();
      state.message.clear();
    }
    else if (key == Key::NoKey && field.Append(event.point))
      state.message.clear();
    else if (key == Key::Left || key == Key::Right)
      field.Move(key == Key::Left ? -1 : 1, 0);
    else if (key == Key::Up || key == Key::Down)
      field.Move(0, key == Key::Up ? -1 : 1);
  }
  if (action == Key::NoKey)
    action = DrawKeypad(state, own);
  if (quiet)
    action = Key::NoKey;
  if (action == Key::Enter && field.cursor < 0)
  {
    action = Key::Escape;
    submit = false;
  }
  if (action == Key::Enter && !submit)
  {
    state.message.clear();
    if (field.cursor == field.OkKey())
      submit = true;
    else if (field.cursor == field.EraseKey())
      field.Erase();
    else if (field.Append(field.Keys()[field.cursor]) && field.direct &&
             field.Keys() == CodeMenu::NUMBERS && field.text.size() - field.text.find('#') == 5)
      field.cursor = field.OkKey();
  }
  // Six letters may be the start of a longer code, so only a full field moves on to OK.
  if (field.cup && field.text.size() == RoomCodes::CUP_MAX && action == Key::Enter && !submit)
    field.cursor = field.OkKey();
  // The fourth letter is the only confirmation needed. A later frame with
  // the same field contents must never resubmit a refused or cancelled join.
  if (action != Key::Escape && field.text.size() == 4 && state.mode == OnlineMode::Room)
    submit = true;
  auto code = submit ? field.Complete() : std::string();
  if (submit && code.empty())
    state.message = field.cup ? RoomCodes::CUP_INCOMPLETE :
                    RoomCodes::Words(field.direct ? RoomCodes::Result::InvalidFriend :
                                                   RoomCodes::Result::InvalidRoom);
  else if (submit && field.direct && (own.empty() || own == code))
  {
    // While the lookup is pending keep the live hint, so the answer replaces it.
    if (!own.empty())
      state.message = RoomCodes::Words(RoomCodes::Result::Own);
    code.clear();
  }
  std::lock_guard lock(s_lock);
  if (s_state.shown != state.shown || s_state.answer.choice != Choice::None)
    return;
  s_state.field = field;
  s_state.message = state.message;
  s_state.quiet_until = state.quiet_until;
  if (action == Key::Escape || !code.empty())
  {
    TextEntry::ChangePage();
    TextEntry::SetTyping(false);
    s_state.shown = std::chrono::steady_clock::now();
    s_state.typing = false;
    s_state.page = Page::Modes;
    s_state.message.clear();
    if (!code.empty() && !(state.mode == OnlineMode::Room && s_state.modes.AskJoinSize()))
      s_state.answer = {Choice::Fighter, code, true, state.mode};
  }
}

// With s_lock held. The app's new code first, else the last one.
std::string CupCode()
{
  if (auto code = YouGame::TakeCupCode(); !code.empty())
    s_cup_code = std::move(code);
  return s_cup_code;
}

// With s_lock held: the code box of `mode`.
void OpenCode(OnlineMode mode, std::string code = {})
{
  s_state.page = Page::Code;
  s_state.mode = mode;
  s_state.field = {};
  s_state.field.direct = mode == OnlineMode::Direct;
  s_state.field.cup = mode == OnlineMode::Cup;
  s_state.field.text = std::move(code);
  if (!s_state.field.text.empty())
    s_state.field.cursor = s_state.field.OkKey();
  s_state.typing = true;
}

// With s_lock held. Only the app's code opens the box by itself. The last one waits in TOURNAMENT.
bool OpenAppsCup()
{
  if (!YouGame::ModeReady(OnlineMode::Cup))
    return false;
  auto code = YouGame::TakeCupCode();
  if (code.empty())
    return false;
  s_cup_code = std::move(code);
  s_state.modes = {ModeMenu::Level::Online, 2};
  OpenCode(OnlineMode::Cup, s_cup_code);
  return true;
}

void DrawModes(State& state)
{
  auto& menu = state.modes;
  if (menu.PickingSize() && !YouGame::ModeReady(OnlineMode::LocalTeams))
  {
    // The app withdrew the option while it was open. Consume the old page's confirm.
    std::lock_guard lock(s_lock);
    if (s_state.shown == state.shown && s_state.answer.choice == Choice::None)
    {
      TextEntry::ChangePage();
      s_state.modes.Back();
      s_state.message = "Not ready yet";
      s_state.shown = std::chrono::steady_clock::now();
    }
    return;
  }
  Key action = Key::NoKey;
  for (const auto& input : TextEntry::Drain())
  {
    if (input.spent || (input.pad && !input.pad_released))
      continue;
    const bool space = input.point == U' ' && input.space_press &&
                       std::chrono::steady_clock::now() - state.shown >= std::chrono::seconds(1);
    const Key key = space ? Key::Enter : input.key;
    if (key == Key::Enter || key == Key::Escape)
    {
      action = key;
      break;
    }
    if (input.pad && !input.from_centre)
      continue;
    if (key == Key::Left || key == Key::Right || key == Key::Tab)
      menu.Move(true, key == Key::Right || (key == Key::Tab && !input.shift));
    if (key == Key::Up || key == Key::Down)
      menu.Move(false, key == Key::Down);
  }
  if (action == Key::NoKey)
    action = DrawButtons(menu, state.message);
  if (action == Key::Enter && menu.cursor < 0)
    action = Key::Escape;
  std::lock_guard lock(s_lock);
  if (s_state.shown != state.shown || s_state.answer.choice != Choice::None)
    return;
  if (action != Key::NoKey)
  {
    if (!s_state.pending_set)
      s_state.message.clear();
    TextEntry::ChangePage();
    s_state.shown = std::chrono::steady_clock::now();
    if (s_state.pending_set && action == Key::Enter && (!menu.Root() || menu.cursor == 2))
      return;  // Every mode would replace the one room carrying this report.
    if (action == Key::Escape && !menu.Back())
      s_state.answer = {Choice::Offline, {}, true};
    if (action == Key::Enter && menu.Pick())
    {
      const auto mode = menu.At(menu.cursor).mode;
      if (menu.level == ModeMenu::Level::Friends && menu.cursor == 0)
        menu = {ModeMenu::Level::Create};
      else if (mode == OnlineMode::Cup || mode == OnlineMode::Direct ||
               (mode == OnlineMode::Room && menu.cursor == 2))
      {
        OpenCode(mode, mode == OnlineMode::Cup ? CupCode() : std::string());
        TextEntry::SetTyping(true);
      }
      else if (menu.level == ModeMenu::Level::JoinSize)
      {
        if (!s_state.field.text.empty())
          s_state.answer = {Choice::Fighter, s_state.field.text, true, mode};
      }
      else
        s_state.answer = {Choice::Fighter, {}, true, mode};
    }
  }
  s_state.modes = menu;
}
}  // namespace

bool CanShowHint(bool online, std::string_view scene, std::string_view sequence,
                 bool game_entry)
{
  return !online && !game_entry && scene != "scSelctCharacter" &&
         Orca::UX::MenusScene(scene, sequence);
}

void ShowSearchHint(bool active, OnlineMode mode)
{
  std::lock_guard lock(s_lock);
  s_search_hint = active ? SearchHint(mode) : std::string_view{};
}

void Ask(std::string message, std::string close, bool connected)
{
  Show(Page::Ask, std::move(message), {}, std::move(close), connected);
}

void AskOver(std::string message)
{
  Show(Page::Ask, std::move(message), {}, "Back");
  std::lock_guard lock(s_lock);
  s_state.over = true;
}

void AskRetry(std::string message)
{
  Show(Page::Ask, std::move(message), {}, "Play offline", false, true);
}

void AskLobby(std::string message, std::string close, bool connected)
{
  Show(Page::Ask, std::move(message), {}, std::move(close), connected, false, true);
}

std::vector<Seat> Seats(const Peers& peers, u8 ready_mask, std::span<const std::string> names)
{
  std::vector<Seat> seats;
  const auto& r = peers.Roster();
  for (const auto& row : std::span(r.ports, r.n_ports))
  {
    // Project+ uses team 0 for red and 1 for blue. Other rosters may use opaque IDs.
    u8 colour = row.port;
    if (row.team_id <= 1)
      colour = row.team_id;
    else if (row.team_id != OMC_TEAM_NONE)
    {
      for (size_t i = 0; i < seats.size(); ++i)
      {
        if (r.ports[i].team_id == row.team_id)
        {
          colour = seats[i].colour;
          break;
        }
      }
    }
    const auto name = row.peer_id < names.size() && !names[row.peer_id].empty() ?
                          names[row.peer_id] : "Player " + std::to_string(row.port + 1);
    seats.push_back({row.port, colour, row.peer_id == peers.LocalPeer(),
                     (ready_mask & (1u << row.peer_id)) != 0, name});
  }
  return seats;
}

void TeamLineup(const Peers* peers, std::span<const std::string> names)
{
  std::lock_guard lock(s_lock);
  s_team_port.reset();
  s_team_stage.clear();
  s_team_lineup = peers ? Seats(*peers, 0, names) : std::vector<Seat>{};
}

void TeamPort(const Peers* lineup, std::string stage)
{
  std::lock_guard lock(s_lock);
  s_team_stage = std::move(stage);
  s_team_port.reset();
  if (!lineup)
    return;
  for (const auto& row : lineup->LocalSeats())
  {
    if (row.local_seat == 0 && row.team_id <= 1)
      s_team_port = Seat{row.port, row.team_id, true, false};
  }
}

void WaitRoster(const Peers& peers, u8 ready_mask, bool doubles)
{
  const char* mode = doubles ? "" : peers.IsFriends() ? "Friends" :
                                    peers.IsRanked()  ? "Ranked" : "Unranked";
  const bool picking = (ready_mask & (1u << peers.LocalPeer())) == 0;
  auto seats = Seats(peers, ready_mask);
  if (doubles)
  {
    std::lock_guard lock(s_lock);
    if (s_team_lineup.size() == seats.size())
    {
      for (size_t i = 0; i < seats.size(); ++i)
      {
        seats[i].name = s_team_lineup[i].name;
        s_team_lineup[i].ready = seats[i].ready;
      }
      // A remote Ready must not cover the local player's fighter selection.
      if (picking && ready_mask && s_state.page == Page::Closed)
        return;
    }
  }
  Show(Page::Wait, mode, {}, {}, false, false, false, picking, std::move(seats), doubles);
}

void ReachMenus()
{
  std::lock_guard lock(s_lock);
  if (s_state.seats.empty())
    TextEntry::SetPadToGame(false);
}

void WaitLobby(std::string status)
{
  Show(Page::Wait, std::move(status), {}, {}, false, false, true);
}

void Wait(std::string code, std::string status, bool pad_to_game)
{
  if (!code.empty())
    status.clear();
  Show(Page::Wait, std::move(status), std::move(code), {}, false, false, false, pad_to_game);
}

void ConfirmSet(std::string score)
{
  Show(Page::Wait, std::move(score), {});
  std::lock_guard lock(s_lock);
  s_state.pending_set = true;
}

void PendingOnline(bool visible)
{
  // B can also dismiss ONLINE. Keep the reason with the hidden page so opening
  // PLAY ONLINE again cannot offer code entry while the finder is still busy.
  Show(visible ? Page::Modes : Page::Closed, "Waiting for your last set to be confirmed.", {});
  std::lock_guard lock(s_lock);
  s_state.pending_set = true;
  s_state.from_game = true;
}

bool FinishPending(std::string score)
{
  std::lock_guard lock(s_lock);
  if (!s_state.pending_set)
    return false;
  s_state.pending_set = false;
  if (s_state.page != Page::Modes)
    return false;
  s_state.message = std::move(score);
  return true;
}

void Close()
{
  Show(Page::Closed, {}, {});
}

void Arm()
{
  std::lock_guard lock(s_lock);
  s_used = true;
}

bool Reopen()
{
  std::lock_guard lock(s_lock);
  if (!s_used)
    return false;
  NOTICE_LOG_FMT(ROLLBACK, "omc: join panel asked open (Escape or Z+Start)");
  s_state.answer = {Choice::Open, {}};
  return true;
}

void PlayOnline()
{
  bool typing = false;
  {
    std::lock_guard lock(s_lock);
    if (!s_used || s_state.page != Page::Closed || s_state.answer.choice != Choice::None)
      return;
    if (!s_state.pending_set)
      s_state = {};
    s_state.page = Page::Modes;
    if (!s_state.pending_set)
      OpenAppsCup();
    s_state.shown = std::chrono::steady_clock::now();
    s_state.from_game = true;
    typing = s_state.typing;
  }
  TextEntry::SetCapturing(true, true);
  if (typing)
    TextEntry::SetTyping(true);
}

bool OfferCup()
{
  if (!YouGame::HasCupCode())
    return false;
  {
    std::lock_guard lock(s_lock);
    if (!s_used || s_state.page != Page::Closed || s_state.answer.choice != Choice::None ||
        s_state.pending_set)
      return false;
    s_state = {};
    if (!OpenAppsCup())
      return false;
    s_state.shown = std::chrono::steady_clock::now();
    s_state.quiet_until = s_state.shown + CONFIRM_DELAY;
    s_state.from_game = true;
  }
  TextEntry::SetCapturing(true, true);
  TextEntry::SetTyping(true);
  return true;
}

void EnterRoomCode(std::string message)
{
  Show(Page::Code, std::move(message), {});
  std::lock_guard lock(s_lock);
  s_state.modes = {ModeMenu::Level::Friends, 2};
  s_state.mode = OnlineMode::Room;
  s_state.from_game = true;
  s_state.typing = true;
  TextEntry::SetTyping(true);
}

bool JoiningRoom()
{
  std::lock_guard lock(s_lock);
  return s_state.page == Page::Wait && s_state.from_game && s_state.mode == OnlineMode::Room &&
         !s_state.field.text.empty();
}

void BackFromFighters(OnlineMode mode, std::string code, std::string message)
{
  if (mode == OnlineMode::Cup)
  {
    Show(Page::Code, std::move(message), {});
    std::lock_guard lock(s_lock);
    s_state.modes = {ModeMenu::Level::Online, 2};
    if (code.empty())
      code = CupCode();
    s_cup_code = code;
    OpenCode(mode, std::move(code));
    s_state.from_game = true;
    TextEntry::SetTyping(true);
    return;
  }
  if (mode == OnlineMode::Direct)
  {
    const bool edit = !code.empty();
    Show(edit ? Page::Code : Page::Modes, std::move(message), {});
    std::lock_guard lock(s_lock);
    s_state.modes = {ModeMenu::Level::Friends, 1};
    s_state.mode = mode;
    s_state.field.direct = true;
    s_state.field.text = std::move(code);
    s_state.from_game = true;
    s_state.typing = edit;
    TextEntry::SetTyping(edit);
    return;
  }
  if (Info(mode).code == ModeCode::Room)
  {
    if (!code.empty())
      return EnterRoomCode(std::move(message));
    Show(Page::Modes, std::move(message), {});
    std::lock_guard lock(s_lock);
    s_state.modes = {mode == OnlineMode::LocalTeams && YouGame::ModeReady(mode) ?
                         ModeMenu::Level::TeamSize : ModeMenu::Level::Create};
    for (int i = 0; i < s_state.modes.Count(); ++i)
      if (s_state.modes.At(i).mode == mode)
        s_state.modes.Focus(i);
    s_state.mode = mode;
    s_state.from_game = true;
    return;
  }
  ModeMenu menu{ModeMenu::Level::Anyone};
  for (int i = 0; i < menu.Count(); ++i)
    if (menu.At(i).mode == mode)
      menu.Focus(i);
  Show(Page::Modes, std::move(message), {});
  std::lock_guard lock(s_lock);
  s_state.modes = menu;
  s_state.from_game = true;
}

bool RefuseSearch(OnlineMode mode, std::string_view reason, std::string message)
{
  if (Info(mode).code == ModeCode::None && mode != OnlineMode::Cup)
    return false;
  std::string code;
  {
    std::lock_guard lock(s_lock);
    if (s_state.page != Page::Wait || !s_state.from_game)
      return false;
    // A typed room can be redirected once to a four-player pool.
    const bool join = s_state.mode == OnlineMode::Room && !s_state.field.text.empty();
    if (s_state.mode != mode && !(join && Info(mode).code == ModeCode::Room))
      return false;
    code = s_state.field.text;
  }
  if (mode == OnlineMode::Direct && RoomCodes::FromError(reason) == RoomCodes::Result::Unavailable)
    code.clear();
  BackFromFighters(mode, std::move(code), std::move(message));
  return true;
}

void OnlineMenu(std::string message)
{
  Show(Page::Modes, std::move(message), {});
  std::lock_guard lock(s_lock);
  s_state.from_game = true;
}

void CupWaiting(std::string message)
{
  std::lock_guard lock(s_lock);
  if (s_state.page == Page::Wait && s_state.mode == OnlineMode::Cup)
    s_state.message = std::move(message);
}

void CupTooLate(std::string_view code, std::string_view line)
{
  std::lock_guard lock(s_lock);
  if (s_state.page == Page::Code && s_state.field.cup && s_state.field.text == code)
    s_state.message = line;
}

void ForgetCup()
{
  std::lock_guard lock(s_lock);
  s_cup_code.clear();
}

void WaitForSearch(OnlineMode mode, std::string code)
{
  const bool doubles = mode == OnlineMode::Teams;
  const char* text = TeamRoom::Private(mode) ? "Opening room..." :
                     doubles ? "Looking for players..." : "Looking for an opponent...";
  Show(Page::Wait, text, {}, {}, false, false, false, false, {}, doubles);
  std::lock_guard lock(s_lock);
  s_state.from_game = true;
  s_state.mode = mode;
  if (mode == OnlineMode::Cup && !code.empty())
    s_cup_code = code;
  s_state.field.text = std::move(code);
}

bool SearchingFromMenu()
{
  std::lock_guard lock(s_lock);
  return s_state.page == Page::Wait && s_state.from_game;
}

bool NewVersion(std::string line)
{
  std::lock_guard lock(s_lock);
  if (s_state.page != Page::Wait)
    return false;
  s_new_version = std::move(line);
  s_new_version_until = std::chrono::steady_clock::now() + NEW_VERSION_SHOWN;
  return true;
}

void VersionNotice(std::string line)
{
  // A notice doesn't open a page or consume a pending Cancel.
  std::lock_guard lock(s_lock);
  if (s_state.page == Page::Wait && !s_state.lobby && s_state.code.empty() &&
      (s_state.mode == OnlineMode::Unranked || s_state.mode == OnlineMode::Ranked ||
       s_state.mode == OnlineMode::Teams))
    s_state.version_notice = std::move(line);
}

void SetOpponent(std::string name)
{
  std::lock_guard lock(s_lock);
  s_opponent = std::move(name);
  s_disconnected_until = {};
}

void RankedScreen(bool active, bool stages)
{
  const auto turn = active ? CurrentSetTurn() : SetTurn{};
  const bool capture = active && (stages || turn.kind == SetTurn::Kind::Ping);
  std::lock_guard lock(s_lock);
  const bool changed = turn.kind != s_turn.kind || turn.game != s_turn.game ||
                       turn.allowed != s_turn.allowed || turn.mine != s_turn.mine;
  s_turn = turn;
  // Never replace Leave or an incoming status message with the set's controls.
  if (s_state.page != Page::Closed && s_state.page != Page::Ranked)
    return;
  if (capture != (s_state.page == Page::Ranked))
  {
    s_state = {.page = capture ? Page::Ranked : Page::Closed,
               .shown = std::chrono::steady_clock::now()};
    TextEntry::SetCapturing(capture, true);
  }
  else if (capture && changed)
  {
    s_state.shown = std::chrono::steady_clock::now();
    TextEntry::ChangePage();
  }
}

void RankedDisconnected()
{
  std::lock_guard lock(s_lock);
  s_disconnected_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
}

void StagePick(std::string them, u32 seconds)
{
  std::lock_guard lock(s_lock);
  s_stage_line = {std::move(them), seconds,
                  std::chrono::steady_clock::now() + std::chrono::milliseconds(1500)};
}

Answer Take()
{
  std::lock_guard lock(s_lock);
  return std::exchange(s_state.answer, {});
}

void ChooseForTests(Choice choice)
{
  std::lock_guard lock(s_lock);
  s_state.answer = {.choice = choice, .from_game = s_state.from_game, .over = s_state.over};
}

void TournamentForTests()
{
  std::lock_guard lock(s_lock);
  OpenCode(OnlineMode::Cup, CupCode());
}

std::string CodeForTests()
{
  std::lock_guard lock(s_lock);
  return s_state.page == Page::Code ? s_state.field.text : std::string();
}

std::string MessageForTests()
{
  std::lock_guard lock(s_lock);
  if (s_state.page == Page::Closed)
    return {};
  const std::string newer = NewVersionLine();
  return s_state.message + (s_state.version_notice.empty() ? "" : "\n" + s_state.version_notice) +
         (newer.empty() ? "" : "\n" + newer);
}

bool WantsMappedA()
{
  std::lock_guard lock(s_lock);
  return s_state.page != Page::Closed && !s_state.typing;
}

void Draw()
{
  Draw(YouGame::StartedByApp());
}

void Draw(bool by_app)
{
  State state;
  SetTurn turn;
  std::optional<Seat> team_port;
  std::string team_stage;
  std::string_view search_hint;
  std::string opponent;
  StageLine stage_line;
  {
    std::lock_guard lock(s_lock);
    state = s_state;
    state.new_version = NewVersionLine();
    if (std::chrono::steady_clock::now() < s_stage_line.until)
      stage_line = s_stage_line;
    turn = s_turn;
    team_port = s_team_port;
    if (team_port && state.page == Page::Closed)
      state.seats = s_team_lineup;
    team_stage = s_team_stage;
    search_hint = s_search_hint;
    if (std::chrono::steady_clock::now() < s_disconnected_until)
      turn.kind = SetTurn::Kind::Disconnected;
    if (turn.kind != SetTurn::Kind::Off)
      opponent = s_opponent;
  }
  const bool reset = s_shown != state.page || state.shown != s_shown_at;
  state.signed_in = YouGame::CanSignOut();
  state.by_app = by_app;
  // A departure can replace Keep playing with a fresh Ask without a Closed frame in between.
  if (std::exchange(s_shown, state.page) != state.page ||
      ((state.page == Page::Ask || state.page == Page::Ranked || state.page == Page::Wait) &&
       state.shown != s_shown_at))
  {
    s_shown_at = state.shown;
    NOTICE_LOG_FMT(ROLLBACK, "omc: join panel {}",
                   state.page == Page::Closed ? "closed" :
                   state.page == Page::Modes  ? "online" :
                   state.page == Page::Ranked ? "ranked" :
                   state.page == Page::Ask    ? "open (ask)" :
                                                "open (wait)");
    // Past the end: clamped to the last item below, which is the close item on an Ask page.
    s_focus = state.connected ? SIZE_MAX : 0;
    s_focus_changed = true;
    s_copied = false;
    s_await_centre = true;
    s_told_spent = false;
    if (state.page != Page::Ask)
      TextEntry::ForgetImGuiText();
  }
  if (state.page == Page::Ranked ||
      (state.page == Page::Closed && turn.kind != SetTurn::Kind::Off))
    return DrawRanked(turn, opponent, state.page == Page::Ranked, reset);
  if (state.page == Page::Closed)
  {
    if (stage_line.seconds != 0)
      return DrawStagePick(stage_line);
    if (!team_port && search_hint.empty() && team_stage.empty())
      return;
    const auto display = ImGui::GetIO().DisplaySize;
    if (display.x > 0 && display.y > 0)
    {
      const float unit = Orca::UX::OverlayUnit(display.y);
      if (team_port && state.seats.size() == 4)
      {
        auto* dl = ImGui::GetForegroundDrawList();
        const float width = std::min(display.x / 4, 33.f * unit);
        for (const auto& seat : state.seats)
        {
          const float x = display.x / 2 + (seat.port - 2.f) * width;
          const ImVec2 a{x + unit * 0.2f, unit * 0.5f}, b{x + width - unit * 0.2f, unit * 8};
          dl->PushClipRect(a, b, true);
          Kit::Plate(dl, a, b, unit, Kit::PortTone(seat.colour));
          const auto tag = fmt::format("P{}  {}{}{}", seat.port + 1, seat.colour ? "Blue" : "Red",
                                       seat.local ? "  You" : "", seat.ready ? "  Ready" : "");
          Kit::Label(dl, {x + unit, unit}, unit, tag, 2.5f);
          Kit::Label(dl, {x + unit, 4.2f * unit}, unit, seat.name, 2.8f);
          dl->PopClipRect();
        }
        return;
      }
      if (!team_port)
      {
        Kit::LabelPlate(ImGui::GetForegroundDrawList(), {display.x / 2, unit}, unit,
                        search_hint.empty() ? std::string_view(team_stage) : search_hint, 3,
                        Kit::Align::Centre, Kit::Tone::Blue);
        return;
      }
      const auto label =
          fmt::format("P{}  {}", team_port->port + 1, team_port->colour ? "Blue" : "Red");
      Kit::LabelPlate(ImGui::GetForegroundDrawList(), {display.x / 2, unit}, unit, label, 3,
                      Kit::Align::Centre, Kit::PortTone(team_port->colour));
    }
    return;
  }
  if (state.page == Page::Modes)
    return DrawModes(state);
  if (state.page == Page::Code)
    return DrawCode(state);
  if (state.page == Page::Wait && TeamRoomPanel::Draw(reset))
    return;
  if (state.page == Page::Wait && state.from_game && Info(state.mode).code != ModeCode::Room)
  {
    const auto elapsed = std::chrono::steady_clock::now() - state.shown;
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
    // Also for a cup: its deadline is the server's clock, and no message says what time that is.
    state.elapsed = fmt::format("{}:{:02}", seconds / 60, seconds % 60);
  }
  if (state.page == Page::Wait && state.mode == OnlineMode::Room)
  {
    if (state.field.text.empty())
      state.field.text = YouGame::RoomCode();
    state.host = YouGame::RoomHostName();
  }

  std::vector<Item> items;
  for (const std::vector<Item>& row : RowsOf(state))
    items.insert(items.end(), row.begin(), row.end());
  s_focus = std::min(s_focus, items.size() - 1);
  const auto focus = [&](std::size_t item) {
    s_focus_changed = s_focus_changed || item != s_focus;
    s_focus = item;
    const bool typing = items[item] == Item::Code;
    if (std::exchange(state.typing, typing) != typing)
    {
      std::lock_guard lock(s_lock);
      if (s_state.shown == state.shown)
      {
        s_state.typing = typing;
        // The keyboard's letters type the code: none is a mapped A or B (UX/DialogInput.h).
        TextEntry::SetTyping(typing);
      }
    }
  };
  for (const TextEntry::Event& input : TextEntry::Drain())
  {
    const bool typing = items[s_focus] == Item::Code;
    // Space is A to a keyboard player in the app, but comes as text while the panel is open. Off the
    // code field it is Enter, under every rule for Enter below. The game's own Space can still be
    // held as the panel opens: its repeats never press, and its first one may come only now, so on
    // every page Space waits out the first second.
    const bool space = input.key == Key::NoKey && input.point == U' ' && !typing;
    if (space && (!input.space_press ||
                  std::chrono::steady_clock::now() - state.shown < CONFIRM_DELAY))
    {
      continue;
    }
    TextEntry::Event space_as_enter;
    space_as_enter.key = Key::Enter;
    const TextEntry::Event& event = space ? space_as_enter : input;
    // A waiting page's lone Cancel (searching). While the game still has the pads (PadCaptured), A
    // and B answer its own questions, so only the keyboard's Escape or a click cancels. Once the
    // panel keeps the pads, nothing else takes them: A, B or Enter cancels too, after the panel's
    // first second, the pad's only once that pad let go of every button.
    const bool lone_cancel = state.page == Page::Wait && state.code.empty();
    // Waiting in the lobby (WaitLobby): no select under it, and the game reads no pad while it is
    // open. Its lone Leave stops the game: A or Enter presses it; B or Escape only hides the panel.
    const bool lobby_wait = state.page == Page::Wait && state.lobby;
    // Which pad presses reach the lobby's Leave, and whether it takes them: tests that press it with
    // a scripted pad read this line (a press that never shows here never reached the panel).
    if (lobby_wait && event.pad)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: join panel pad {} (let go first: {}, up {} ms)",
                     event.key == Key::Enter  ? "A" :
                     event.key == Key::Escape ? "B" :
                                                "move",
                     event.pad_released ? "yes" : "no",
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - state.shown)
                         .count());
    }
    // One press does one thing. An A, B, Enter or Escape still going since the page before was meant
    // for that one, however often it is seen again: the A that cancelled a search must not start the
    // next one from the page that follows.
    if (event.spent)
    {
      if (!std::exchange(s_told_spent, true))
      {
        NOTICE_LOG_FMT(ROLLBACK, "omc: join panel: {} was pressed for the page before",
                       event.pad ? "the pad's button" : "the key");
      }
      continue;
    }
    // Over SELECT MODE a fresh pad press can cancel, once the opening press is up.
    if (state.from_game && event.pad && !event.pad_released)
      continue;
    // A click outside the panel while the page's menu is open (TextEntry::PressOutside) closes an
    // Ask page or the lobby's wait, as Escape does, but never cancels a search or a hosted game.
    if (event.outside && state.page == Page::Wait && !lobby_wait)
      continue;
    if (lone_cancel && !lobby_wait && !state.from_game &&
        !(state.pending_set && event.key == Key::Escape) && (event.pad || event.key == Key::Enter) &&
        (!TextEntry::PadCaptured() || (event.pad && !event.pad_released) ||
         std::chrono::steady_clock::now() - state.shown < CONFIRM_DELAY))
    {
      continue;
    }
    // Its Leave stops the game, and it opens the moment the other player leaves, often over the
    // results while this player mashes A through them: a pad press counts only once the panel has
    // been up a second and that pad has let go of every button. Enter and a click work at once.
    if (lobby_wait && event.pad &&
        (!event.pad_released || std::chrono::steady_clock::now() - state.shown < CONFIRM_DELAY))
    {
      continue;
    }
    // On an Ask page that opened by itself (see below) the player may still be moving the stick or
    // pressing B in the results. For its first second a pad neither moves the focus off the page's
    // offer nor closes it, and a stick held on past it has to come back to the centre first.
    if (state.page == Page::Ask && !state.message.empty() && event.pad && event.key != Key::Enter)
    {
      if (std::chrono::steady_clock::now() - state.shown < CONFIRM_DELAY)
        continue;
      if (event.key != Key::Escape && s_await_centre && !event.from_centre)
        continue;
      s_await_centre = s_await_centre && event.key == Key::Escape;
    }
    // An Ask page with a message opened by itself (the other player left, a search failed), often
    // over the results or in place of Keep playing: the A or Enter already on its way was meant for
    // what was there before, and would start a new search. A click works at once.
    if (state.page == Page::Ask && !state.message.empty() && event.key == Key::Enter &&
        ((event.pad && !event.pad_released) ||
         std::chrono::steady_clock::now() - state.shown < CONFIRM_DELAY))
    {
      continue;
    }
    if (event.key == Key::Enter || event.key == Key::Escape)
    {
      NOTICE_LOG_FMT(ROLLBACK, "omc: join panel: {} {}", event.pad ? "pad" : "key",
                     event.key == Key::Enter ? "confirms" : "goes back");
    }
    if (event.key == Key::Escape && lobby_wait)
      Choose(Choice::Offline, state.shown);
    else if (event.key == Key::Escape)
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
  std::optional<std::size_t> clicked, hovered;
  const bool no_controller = !HasController();
  const float height =
      Layout(nullptr, state, no_controller, unit, centre, 0, width, &clicked, &hovered);
  // Before its menus the game is still booting and may ask its own question (its first start's
  // "Create save file?"), answered with the pad that reaches it under this page: the page keeps to
  // the top edge with no dimming, so the question shows through.
  const bool booting = TextEntry::Capturing() && !TextEntry::PadCaptured();
  const float top = booting ? unit : std::max(0.0f, (display.y - height) / 2);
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
    if (state.from_game && state.page == Page::Wait)
      dl->AddRectFilled({0, 0}, display, IM_COL32(4, 10, 24, 255));
    else if (!booting)
      dl->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 150));
    Kit::Plate(dl, min, max, unit, Kit::Tone::Panel);
    Layout(dl, state, no_controller, unit, centre, top, width, &clicked, &hovered);
  }
  ImGui::End();
  TextEntry::SetFormRect(min.x, min.y, max.x, max.y);
  if (clicked)
  {
    focus(*clicked);
    if (items[*clicked] != Item::Code)
      Press(items[*clicked], state);
  }
  // The pointer moving onto a button takes the focus there, as the D-pad would; the join code's
  // field takes it on a click only, and keeps it while it is being typed into.
  else if (hovered && items[*hovered] != Item::Code && items[s_focus] != Item::Code)
  {
    focus(*hovered);
  }
}
}  // namespace Omc::JoinPanel
