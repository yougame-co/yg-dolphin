// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>
namespace ImStb
{
#include <imstb_textedit.h>
}

#include "Common/ScopeGuard.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Omc/LocalPad.h"
#include "Core/Omc/ModeMenu.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/PadKeys.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControllerEmu/Control/Control.h"

namespace TE = Orca::UX::TextEntry;

namespace
{
std::u32string Typed(const TE::Drained& events)
{
  std::u32string text;
  for (const TE::Event& event : events)
  {
    if (event.key == TE::Key::NoKey)
      text += event.point;
  }
  return text;
}

struct Capture
{
  Capture() { TE::SetCapturing(true); }
  ~Capture() { TE::SetCapturing(false); }
};
}  // namespace

TEST(OmcPlayOnline, PlayOnlineOpensWithoutRequestingAnOpponent)
{
  namespace Panel = Omc::JoinPanel;
  const Common::ScopeGuard cleanup([] { Panel::Close(); });
  Panel::Close();
  Panel::Arm();
  Panel::PlayOnline();
  EXPECT_TRUE(TE::PadCaptured());
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  Panel::PlayOnline();  // The other confirm check cannot turn the same press into Find.
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
}

TEST(OmcPlayOnline, ANewPadPressCancelsEvenAcrossSearchUpdates)
{
  namespace Panel = Omc::JoinPanel;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};  // Drain the panel's input without drawing.
  ImGui::GetIO().IniFilename = nullptr;
  TE::ForgetPressesForTest();
  Panel::Arm();
  Panel::WaitForSearch();
  EXPECT_TRUE(TE::PadCaptured());
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  TE::PressFromPad(TE::Key::Enter, false);  // Still holding the opening press.
  Panel::Draw();
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  Panel::Wait({}, "Looking for an opponent...");
  TE::PressFromPad(TE::Key::Escape, true);
  Panel::Draw();
  Panel::Wait({}, "Connecting...");
  const auto cancel = Panel::Take();
  EXPECT_EQ(cancel.choice, Panel::Choice::Cancel);
  EXPECT_TRUE(cancel.from_game);
  EXPECT_TRUE(cancel.ClosesAfterLeave());
  Panel::Close();
  EXPECT_FALSE(TE::PadCaptured());
  EXPECT_TRUE(Panel::Reopen());
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::Open);
  Panel::Close();
  Panel::Draw();
  ImGui::DestroyContext(context);
}

TEST(OmcPlayOnline, APadPressCancelsASearchStartedFromThePanel)
{
  namespace Panel = Omc::JoinPanel;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};
  ImGui::GetIO().IniFilename = nullptr;
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    Panel::Draw();
    ImGui::DestroyContext(context);
  });
  const auto past_the_first_second = [] {
    std::this_thread::sleep_for(std::chrono::milliseconds(1050));
  };
  const auto pad = [](TE::Key key, bool released) {
    TE::PressFromPad(key, released);
    Panel::Draw();
    return Panel::Take().choice;
  };
  TE::ForgetPressesForTest();
  Panel::Arm();

  // Before the game's menus it has the pads: neither they nor Enter cancel, Escape does.
  Panel::Wait({}, "Looking for an opponent...", true);
  Panel::Draw();
  EXPECT_FALSE(TE::PadCaptured());
  past_the_first_second();
  EXPECT_EQ(pad(TE::Key::Enter, true), Panel::Choice::None);
  TE::Press(TE::Key::Enter, false);
  Panel::Draw();
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  TE::Press(TE::Key::Escape, false);
  Panel::Draw();
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::Cancel);
  Panel::Close();
  Panel::Draw();

  // From the menus on the panel keeps the pads, so A and B cancel.
  for (const TE::Key key : {TE::Key::Enter, TE::Key::Escape})
  {
    Panel::Wait({}, "Looking for an opponent...");
    EXPECT_TRUE(TE::PadCaptured());
    EXPECT_EQ(pad(key, true), Panel::Choice::None);  // The first second: A still mashed.
    past_the_first_second();
    Panel::Wait({}, "Connecting...");  // An update doesn't start the second again.
    EXPECT_EQ(pad(key, false), Panel::Choice::None);  // Still holding the opening press.
    TE::PressFromPad(key, true);
    Panel::Draw();
    Panel::Wait({}, "Still looking...");  // Nor does it drop the Cancel.
    const auto cancel = Panel::Take();
    EXPECT_EQ(cancel.choice, Panel::Choice::Cancel);
    EXPECT_FALSE(cancel.from_game);
    Panel::Close();
    Panel::Draw();
  }
}

TEST(OmcPlayOnline, MappedConfirmReadsOnlyAAndPreservesTheInputGate)
{
  GCPad pad(0);
  auto& buttons = *pad.GetGroup(PadGroup::Buttons);
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard restore([gate] { ControlReference::SetInputGate(gate); });
  // Fixed expressions stand in for the player's bindings, without polling a device.
  auto& a = *buttons.controls[0]->control_ref;
  buttons.controls[1]->control_ref->SetExpression("1.0");
  ControlReference::SetInputGate(false);
  EXPECT_FALSE(Omc::MappedConfirm(buttons));
  a.SetExpression("1.0");
  EXPECT_TRUE(Omc::MappedConfirm(buttons));
  EXPECT_FALSE(ControlReference::GetInputGate());
  EXPECT_FALSE(a.GetState<bool>());
  ControlReference::SetInputGate(true);
  EXPECT_TRUE(Omc::MappedConfirm(buttons));
  EXPECT_TRUE(ControlReference::GetInputGate());
}

TEST(OmcPlayOnline, MappedMenuButtonsReadsAAndB)
{
  GCPad pad(0);
  auto& buttons = *pad.GetGroup(PadGroup::Buttons);
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard restore([gate] { ControlReference::SetInputGate(gate); });
  ControlReference::SetInputGate(false);
  const auto find = [&](const char* name) -> ControlReference& {
    for (const auto& c : buttons.controls)
    {
      if (c->name == name)
        return *c->control_ref;
    }
    ADD_FAILURE() << name;
    return *buttons.controls[0]->control_ref;
  };
  auto& a = find(GCPad::A_BUTTON);
  auto& b = find(GCPad::B_BUTTON);
  find(GCPad::X_BUTTON).SetExpression("1.0");  // Other buttons never count.
  EXPECT_EQ(Omc::MappedMenuButtons(buttons), 0);
  b.SetExpression("1.0");
  EXPECT_EQ(Omc::MappedMenuButtons(buttons), PAD_BUTTON_B);
  EXPECT_FALSE(Omc::MappedConfirm(buttons));  // B is not a confirm.
  a.SetExpression("1.0");
  EXPECT_EQ(Omc::MappedMenuButtons(buttons), PAD_BUTTON_A | PAD_BUTTON_B);
  EXPECT_TRUE(Omc::MappedConfirm(buttons));
  EXPECT_FALSE(ControlReference::GetInputGate());
}

TEST(OmcPlayOnline, ShortcutHintOnlyWithoutAnInGameEntry)
{
  using Omc::JoinPanel::CanShowHint;
  EXPECT_FALSE(CanShowHint(false, "muMenuMain", "sqMenuMain", true));
  EXPECT_TRUE(CanShowHint(false, "muMenuMain", "sqMenuMain"));
}

TEST(OmcPlayOnline, HintOnlyOnOfflineMenus)
{
  using Omc::JoinPanel::CanShowHint;
  EXPECT_TRUE(CanShowHint(false, "muMenuMain", "sqMenuMain"));
  EXPECT_FALSE(CanShowHint(false, "scSelctCharacter", "sqVsMelee"));
  EXPECT_FALSE(CanShowHint(true, "muMenuMain", "sqMenuMain"));
  EXPECT_FALSE(CanShowHint(true, "scSelctCharacter", "sqVsMelee"));
  EXPECT_FALSE(CanShowHint(false, "scSelctCharacter", "sqTraining"));
  for (const char* scene : {"scVsResult", "scMelee", "scSelStage", "scMemoryChange", ""})
  {
    SCOPED_TRACE(scene);
    EXPECT_FALSE(CanShowHint(false, scene, "sqVsMelee"));
    EXPECT_FALSE(CanShowHint(true, scene, "sqVsMelee"));
  }
}

TEST(OmcPlayOnline, LeaveIsBetweenFindAndKeepPlayingOnlyWithAnOpponent)
{
  namespace Panel = Omc::JoinPanel;
  using Panel::Choice;
  using TE::Key;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};  // Exercise focus and input without rendering.
  ImGui::GetIO().IniFilename = nullptr;
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    Panel::Draw(true);
    ImGui::DestroyContext(context);
  });
  const auto press = [](Key key, bool by_app = true) {
    TE::Press(key, false);
    Panel::Draw(by_app);
    return Panel::Take();
  };

  TE::ForgetPressesForTest();
  Panel::Ask({}, "Keep playing", true);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Offline);  // Default: keep the opponent.
  press(Key::Up);
  const auto leave = press(Key::Enter);
  EXPECT_EQ(leave.choice, Choice::Leave);
  EXPECT_TRUE(leave.ClosesAfterLeave());  // Same teardown as Find, then back to the game.
  EXPECT_EQ(press(Key::Escape).choice, Choice::Offline);
  TE::PressFromPad(Key::Escape, true);  // B cancels even with Leave focused.
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::Offline);
  press(Key::Up);
  const auto find = press(Key::Enter);
  EXPECT_EQ(find.choice, Choice::Find);
  EXPECT_FALSE(find.ClosesAfterLeave());
  press(Key::Up);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Offline);

  // The other player leaves as this one confirms: the press was meant for the page before.
  Panel::Ask({}, "Keep playing", true);
  press(Key::Up);
  Panel::Ask("The other player left", "Close");
  EXPECT_EQ(press(Key::Enter).choice, Choice::None);
  TE::PressFromPad(Key::Enter, true);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::None);
  std::this_thread::sleep_for(std::chrono::milliseconds(1050));
  TE::PressFromPad(Key::Enter, false);  // Held since before the page opened.
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::None);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Find);
  press(Key::Down);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Offline);
  press(Key::Down);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Find);

  // The lobby already has its own Leave, which returns to the app.
  TE::ForgetPressesForTest();
  Panel::AskLobby({}, "Keep playing", true);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Offline);
  press(Key::Up);
  const auto lobby = press(Key::Enter);
  EXPECT_EQ(lobby.choice, Choice::Lobby);
  EXPECT_FALSE(lobby.ClosesAfterLeave());
  press(Key::Up);
  EXPECT_EQ(press(Key::Enter).choice, Choice::Offline);

  TE::ForgetPressesForTest();
  // A standalone join-code match also has Leave immediately above Keep playing.
  Panel::Ask({}, "Keep playing", true);
  press(Key::Up, false);
  EXPECT_EQ(press(Key::Enter, false).choice, Choice::Leave);
}

// Space, as the app sends it while the panel is open. The panel's input only, without drawing.
class OmcPlayOnlineSpace : public testing::Test
{
protected:
  using Choice = Omc::JoinPanel::Choice;

  void SetUp() override
  {
    m_context = ImGui::CreateContext();
    ImGui::GetIO().DisplaySize = {0, 0};
    ImGui::GetIO().IniFilename = nullptr;
    TE::ForgetPressesForTest();
    // An earlier test's Space must not make this one's first a repeat.
    std::this_thread::sleep_for(TE::SPACE_REPEAT);
  }

  void TearDown() override
  {
    Omc::JoinPanel::Close();
    Omc::JoinPanel::Draw(true);
    ImGui::DestroyContext(m_context);
  }

  static Choice Space(bool by_app = true) { return Line("text 20", by_app); }
  static Choice FreshBack()
  {
    TE::ForgetPressesForTest();
    return Line("key escape");
  }
  static Choice Line(std::string_view line, bool by_app = true)
  {
    EXPECT_TRUE(TE::AppLine(line));
    Omc::JoinPanel::Draw(by_app);
    return Omc::JoinPanel::Take().choice;
  }

  static void PastTheFirstSecond() { std::this_thread::sleep_for(std::chrono::milliseconds(1050)); }

  // A held key's repeats, for 1.3 s.
  static void ExpectHeldPressesNothing()
  {
    for (int i = 0; i < 40; ++i)
    {
      ASSERT_EQ(Space(), Choice::None) << "repeat " << i;
      std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
  }

  ImGuiContext* m_context = nullptr;
};

TEST_F(OmcPlayOnlineSpace, OnlyANewPressCanOpenFightersAndBackRetracesThePages)
{
  namespace Panel = Omc::JoinPanel;
  Panel::Close();
  Panel::Arm();
  Panel::PlayOnline();
  EXPECT_EQ(Line("key right"), Choice::None);
  EXPECT_EQ(Line("key enter"), Choice::None);  // WITH ANYONE
  EXPECT_EQ(Line("key enter"), Choice::None);  // held
  TE::PressFromPad(TE::Key::Enter, false);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::None);
  TE::PressFromPad(TE::Key::Enter, true);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::Fighter);
  Panel::BackFromFighters(Omc::OnlineMode::Unranked);
  TE::ForgetPressesForTest();
  TE::PressFromPad(TE::Key::Escape, true);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::None);
  EXPECT_EQ(Line("key enter"), Choice::None);  // cursor still on WITH ANYONE
  EXPECT_EQ(Line("key enter"), Choice::None);
  TE::ForgetPressesForTest();
  EXPECT_EQ(Line("key enter"), Choice::Fighter);
}

TEST(OmcPlayOnline, AllModesAreVisibleAndOnlyEnabledOnesCanLeaveTheirPage)
{
  using Omc::JoinPanel::ModeMenu;
  for (int page = 0; page < 2; ++page)
  {
    for (int i = 0; i < 3; ++i)
    {
      ModeMenu menu;
      menu.Focus(page);
      ASSERT_FALSE(menu.Pick());
      ASSERT_EQ(menu.Count(), 3);
      menu.Focus(i);
      const bool enabled = Omc::YouGame::ModeReady(menu.At(i).mode);
      EXPECT_EQ(menu.Pick(), enabled);
      EXPECT_EQ(menu.unavailable, !enabled);
      EXPECT_TRUE(menu.Back());
      EXPECT_EQ(menu.cursor, page);
      EXPECT_FALSE(menu.Back());
    }
  }
}

TEST_F(OmcPlayOnlineSpace, KeyboardBackCancelsToFighters)
{
  Omc::JoinPanel::WaitForSearch();
  EXPECT_TRUE(TE::AppLine("key escape"));
  Omc::JoinPanel::Draw(true);
  const auto cancel = Omc::JoinPanel::Take();
  EXPECT_EQ(cancel.choice, Choice::Cancel);
  EXPECT_TRUE(cancel.ClosesAfterLeave());
}

TEST_F(OmcPlayOnlineSpace, StandardEastIsBackOnlyOnTheOnlinePanel)
{
  using namespace Orca::UX;
  namespace Panel = Omc::JoinPanel;
  const Common::ScopeGuard cleanup([] { StopControllerStream(); });
  Snapshot snapshot{.session = "east", .held = true, .pads = {{.seat = 0}}};
  auto sample = [&](bool down) {
    snapshot.pads.front().pressed[1] = down;
    ++snapshot.sequence;
    AcceptAppPads(snapshot);
    return LatestPad().value_or(GCPadStatus{});
  };
  Panel::Close();
  EXPECT_EQ(sample(true).button, PAD_BUTTON_X);
  Panel::Arm();
  Panel::PlayOnline();
  DialogInput::Sample(DialogInput::Source::App, 0, sample(false), true);
  DialogInput::Sample(DialogInput::Source::App, 0, sample(true), true);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::Offline);
  Panel::Close();
  EXPECT_EQ(sample(true).button, PAD_BUTTON_X);
}

TEST_F(OmcPlayOnlineSpace, FourthLetterJoinsOnceAndRefusalClearsTheField)
{
  namespace Panel = Omc::JoinPanel;
  Panel::EnterRoomCode();
  EXPECT_TRUE(TE::Typing());
  EXPECT_EQ(Line("text 796b66"), Choice::None);
  ASSERT_TRUE(TE::AppLine("text 63"));
  Panel::Draw(true);
  const auto join = Panel::Take();
  EXPECT_EQ(join.choice, Choice::Fighter);
  EXPECT_EQ(join.mode, Omc::OnlineMode::Room);
  EXPECT_EQ(join.code, "YKFC");
  Panel::WaitForSearch(join.mode, join.code);
  EXPECT_TRUE(Panel::JoiningRoom());
  EXPECT_EQ(Line("text 66"), Choice::None);
  EXPECT_EQ(Line("text 63"), Choice::Cancel);
  Panel::EnterRoomCode("Room not found.");
  EXPECT_FALSE(Panel::JoiningRoom());
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Choice::None);
  EXPECT_EQ(Panel::MessageForTests(), "Room not found.");
  EXPECT_EQ(Line("text 6b6671"), Choice::None);
  TE::PressFromPad(TE::Key::Enter);  // B on the keypad
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().code, "KFQB");
}

TEST_F(OmcPlayOnlineSpace, RefusedPrivateCreatesReturnToTheTypeMenu)
{
  namespace Panel = Omc::JoinPanel;
  using Omc::OnlineMode;
  for (const auto mode : {OnlineMode::Room, OnlineMode::PrivateTeams, OnlineMode::RoomFreeForAll})
  {
    Panel::WaitForSearch(mode);
    Panel::Wait({}, "Looking for an opponent...");
    ASSERT_TRUE(Panel::RefuseSearch(mode, "search_unavailable", "Rooms aren't available here yet."));
    EXPECT_EQ(Panel::MessageForTests(), "Rooms aren't available here yet.");
    EXPECT_FALSE(TE::Typing());
    EXPECT_EQ(Panel::Take().choice, Choice::None);
    EXPECT_EQ(FreshBack(), Choice::None);  // CREATE ROOM -> WITH FRIENDS.
    EXPECT_TRUE(Panel::MessageForTests().empty());
    EXPECT_EQ(FreshBack(), Choice::None);  // ONLINE.
    EXPECT_EQ(FreshBack(), Choice::Offline);
  }
}

TEST_F(OmcPlayOnlineSpace, RefusedPrivateRedirectReturnsToAnEmptyKeypad)
{
  namespace Panel = Omc::JoinPanel;
  using Omc::OnlineMode;
  for (const auto mode : {OnlineMode::PrivateTeams, OnlineMode::RoomFreeForAll})
  {
    Panel::WaitForSearch(OnlineMode::Room, "YKFB");
    Panel::Wait({}, "Looking for an opponent...");
    ASSERT_TRUE(Panel::RefuseSearch(mode, "search_unavailable", "Rooms aren't available here yet."));
    EXPECT_TRUE(TE::Typing());
    EXPECT_FALSE(Panel::JoiningRoom());
    EXPECT_EQ(Panel::MessageForTests(), "Rooms aren't available here yet.");
    EXPECT_EQ(Line("text 6b6671"), Choice::None);  // Three new letters cannot resubmit.
    TE::PressFromPad(TE::Key::Escape, true);
    Panel::Draw(true);
    EXPECT_EQ(Panel::Take().choice, Choice::None);
    EXPECT_FALSE(TE::Typing());
    EXPECT_EQ(FreshBack(), Choice::None);
    EXPECT_EQ(FreshBack(), Choice::Offline);
  }
}

TEST_F(OmcPlayOnlineSpace, RefusedPrivateDirectReturnsToFriendsOrCorrectableCode)
{
  namespace Panel = Omc::JoinPanel;
  constexpr auto direct = Omc::OnlineMode::Direct;
  Panel::WaitForSearch(direct, "PLAY#314");
  ASSERT_TRUE(Panel::RefuseSearch(direct, "search_unavailable",
                                  "Direct matches aren't available here yet."));
  EXPECT_EQ(Panel::MessageForTests(), "Direct matches aren't available here yet.");
  EXPECT_FALSE(TE::Typing());
  EXPECT_EQ(FreshBack(), Choice::None);
  EXPECT_EQ(FreshBack(), Choice::Offline);
  Panel::WaitForSearch(direct, "PLAY#314");
  ASSERT_TRUE(Panel::RefuseSearch(direct, "bad_code", "Check the code."));
  EXPECT_TRUE(TE::Typing());
  EXPECT_EQ(FreshBack(), Choice::None);
  EXPECT_FALSE(TE::Typing());
}

TEST_F(OmcPlayOnlineSpace, AppLettersBackOutOfFriendsOnePagePerPress)
{
  namespace Panel = Omc::JoinPanel;
  Panel::Close();
  Panel::Arm();
  Panel::PlayOnline();
  EXPECT_EQ(Line("text 7a"), Choice::None);  // Z opens WITH FRIENDS.
  EXPECT_EQ(Line("text 63"), Choice::None);  // C returns to ONLINE.
  EXPECT_EQ(Line("text 63"), Choice::None);  // Held C.
  TE::ForgetPressesForTest();
  EXPECT_EQ(Line("text 43"), Choice::Offline);  // Fresh C, Caps Lock.
}

TEST_F(OmcPlayOnlineSpace, AppLettersCancelSearchAndConfirmThePanel)
{
  namespace Panel = Omc::JoinPanel;
  Panel::WaitForSearch();
  Panel::Wait({}, "Looking for an opponent...");
  EXPECT_EQ(Line("text 62"), Choice::None);  // B is a shoulder key.
  EXPECT_EQ(Line("text 637a"), Choice::None);  // A paste.
  EXPECT_EQ(Line("text 63"), Choice::Cancel);
  Panel::Ask();
  EXPECT_EQ(Line("text 5a"), Choice::Find);
}

TEST_F(OmcPlayOnlineSpace, AppLettersStayTextInAField)
{
  Omc::JoinPanel::Ask();
  TE::SetTyping(true);
  EXPECT_TRUE(TE::AppLine("text 63"));
  EXPECT_TRUE(TE::AppLine("text 5a"));
  std::string typed;
  for (const auto& event : TE::Drain())
  {
    EXPECT_EQ(event.key, TE::Key::NoKey);
    typed.push_back(static_cast<char>(event.point));
  }
  EXPECT_EQ(typed, "cZ");
}

TEST_F(OmcPlayOnlineSpace, UpReachesBackOnBothMenuLevels)
{
  Omc::JoinPanel::Close();
  Omc::JoinPanel::Arm();
  Omc::JoinPanel::PlayOnline();
  EXPECT_EQ(Line("key enter"), Choice::None);
  TE::ForgetPressesForTest();
  EXPECT_EQ(Line("key up"), Choice::None);
  EXPECT_EQ(Line("key enter"), Choice::None);
  TE::ForgetPressesForTest();
  EXPECT_EQ(Line("key up"), Choice::None);
  EXPECT_EQ(Line("key enter"), Choice::Offline);
}

TEST_F(OmcPlayOnlineSpace, FindsAMatchAfterTheFirstSecond)
{
  Omc::JoinPanel::Ask("The other player left", "Close");
  EXPECT_EQ(Space(), Choice::None);
  PastTheFirstSecond();
  EXPECT_EQ(Line("text 612062"), Choice::None);  // "a b", pasted
  EXPECT_EQ(Space(), Choice::Find);
}

// Enter on the same page works at once, but Space is also the game's A.
TEST_F(OmcPlayOnlineSpace, WaitsOutTheFirstSecondOnAPageThePlayerOpened)
{
  Omc::JoinPanel::Ask({}, "Keep playing", true);
  EXPECT_EQ(Space(), Choice::None);
  EXPECT_EQ(Line("key enter"), Choice::Offline);
  PastTheFirstSecond();
  EXPECT_EQ(Space(), Choice::Offline);
}

TEST_F(OmcPlayOnlineSpace, CancelsASearchWhereEnterDoes)
{
  // The game still has the pads: neither cancels.
  Omc::JoinPanel::Wait({}, "Looking for an opponent...", true);
  PastTheFirstSecond();
  EXPECT_EQ(Line("key enter"), Choice::None);
  EXPECT_EQ(Space(), Choice::None);
  Omc::JoinPanel::Close();
  Omc::JoinPanel::Draw(true);

  Omc::JoinPanel::Wait({}, "Looking for an opponent...");
  EXPECT_EQ(Line("key enter"), Choice::None);
  EXPECT_EQ(Space(), Choice::None);
  PastTheFirstSecond();
  EXPECT_EQ(Space(), Choice::Cancel);
}

// Held in the game as the panel opens, and on from the press that starts a search.
TEST_F(OmcPlayOnlineSpace, AHeldOnePressesNothingUntilLetGo)
{
  Omc::JoinPanel::Ask("The other player left", "Close");
  std::this_thread::sleep_for(std::chrono::milliseconds(500));  // before its first repeat
  ExpectHeldPressesNothing();
  std::this_thread::sleep_for(TE::SPACE_REPEAT);
  EXPECT_EQ(Space(), Choice::Find);
  Omc::JoinPanel::Wait({}, "Looking for an opponent...");
  ExpectHeldPressesNothing();
}

TEST_F(OmcPlayOnlineSpace, PressesNothingInTheCodeField)
{
  static const char* s_clipboard;
  s_clipboard = "ABC123";
  ImGui::GetPlatformIO().Platform_GetClipboardTextFn = [](ImGuiContext*) { return s_clipboard; };
  Omc::JoinPanel::Ask({}, "Close");
  PastTheFirstSecond();
  for (int i = 0; i < 6 && !TE::Typing(); ++i)
    Line("key down", false);
  ASSERT_TRUE(TE::Typing());
  Line("key down", false);  // Paste
  Line("key enter", false);
  Line("key up", false);
  ASSERT_TRUE(TE::Typing());
  EXPECT_EQ(Space(false), Choice::None);
  EXPECT_EQ(Line("key enter", false), Choice::Join);  // The code was there to join with.
  s_clipboard = "";
  Line("key down", false);
  Line("key enter", false);
}

// A pad's stick and buttons on a page that opened by itself, over the results the player is still
// moving through. Read as the player's pad is, without drawing.
class OmcPlayOnlineStrayPad : public OmcPlayOnlineSpace
{
protected:
  void SetUp() override
  {
    OmcPlayOnlineSpace::SetUp();
    Orca::UX::DialogInput::ResetForTest();
  }

  void TearDown() override
  {
    OmcPlayOnlineSpace::TearDown();
    Orca::UX::DialogInput::ResetForTest();
  }

  // One sample of the pad: the stick's offset from its centre, and its buttons.
  static Choice Pad(int x, int y, u16 buttons = 0)
  {
    GCPadStatus pad;
    pad.stickX = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_X + x);
    pad.stickY = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_Y + y);
    pad.button = buttons;
    Orca::UX::DialogInput::Sample(Orca::UX::DialogInput::Source::Script, 0, pad);
    Omc::JoinPanel::Draw(true);
    return Omc::JoinPanel::Take().choice;
  }
  static Choice Centre() { return Pad(0, 0); }
  static Choice Confirm()
  {
    Centre();
    return Pad(0, 0, PAD_BUTTON_A);
  }
  static void Ended() { Omc::JoinPanel::Ask("The other player left", "Close"); }
};

TEST_F(OmcPlayOnlineStrayPad, APushInTheFirstSecondLeavesFindAMatch)
{
  for (const u16 dpad : {u16{0}, u16{PAD_BUTTON_DOWN}})
  {
    SCOPED_TRACE(dpad);
    Omc::JoinPanel::Close();
    Omc::JoinPanel::Draw(true);
    Ended();
    Centre();
    Pad(0, dpad ? 0 : -100, dpad);
    PastTheFirstSecond();
    EXPECT_EQ(Confirm(), Choice::Find);
  }
}

TEST_F(OmcPlayOnlineStrayPad, APushAfterTheFirstSecondMovesToClose)
{
  Ended();
  Centre();
  PastTheFirstSecond();
  Pad(0, -100);
  EXPECT_EQ(Confirm(), Choice::Offline);
}

// Pushed before the page opened, or in its first second, and held past it: neither holding on nor
// rolling it another way moves the focus. Once centred, the next push does.
TEST_F(OmcPlayOnlineStrayPad, AStickHeldPastTheFirstSecondMovesNothingUntilCentred)
{
  for (const bool before : {true, false})
  {
    SCOPED_TRACE(before);
    Omc::JoinPanel::Close();
    Omc::JoinPanel::Draw(true);
    Centre();
    if (before)
      Pad(0, 100);
    Ended();
    if (!before)
      Centre();
    Pad(0, 100);
    PastTheFirstSecond();
    Pad(0, 100);
    Pad(80, 80);  // Rolled to the right: a new direction, but no new push.
    Pad(100, 0);
    EXPECT_EQ(Confirm(), Choice::Find);
    Centre();
    Pad(100, 0);
    EXPECT_EQ(Confirm(), Choice::Offline);
  }
}

TEST_F(OmcPlayOnlineStrayPad, BClosesOnlyAfterTheFirstSecond)
{
  Ended();
  Centre();
  EXPECT_EQ(Pad(0, 0, PAD_BUTTON_B), Choice::None);
  PastTheFirstSecond();
  EXPECT_EQ(Pad(0, 0, PAD_BUTTON_B), Choice::None);  // still held
  Centre();
  EXPECT_EQ(Pad(0, 0, PAD_BUTTON_B), Choice::Offline);
}

TEST_F(OmcPlayOnlineStrayPad, KeyboardArrowsAndEscapeWorkAtOnce)
{
  Ended();
  Line("key down");
  PastTheFirstSecond();
  EXPECT_EQ(Line("key enter"), Choice::Offline);
  Omc::JoinPanel::Close();
  Omc::JoinPanel::Draw(true);
  Ended();
  EXPECT_EQ(Line("key escape"), Choice::Offline);
}

// Opened by the player: the pad works at once, a stick rolled on included.
TEST_F(OmcPlayOnlineStrayPad, MovesAtOnceOnAPageThePlayerOpened)
{
  Omc::JoinPanel::Ask({}, "Close");
  Centre();
  Pad(0, -100);
  EXPECT_EQ(Confirm(), Choice::Offline);
  Pad(0, 100);   // To Find a match
  Pad(80, 80);   // and, rolled right, on to Close
  EXPECT_EQ(Confirm(), Choice::Offline);
  Centre();
  EXPECT_EQ(Pad(0, 0, PAD_BUTTON_B), Choice::Offline);
}

// One press does one thing, however long it is held and however often it is reported: every page this
// panel puts up after a choice, or by itself, waits until that button or key was let go.
class OmcPlayOnlineOnePress : public OmcPlayOnlineStrayPad
{
protected:
  using Source = Orca::UX::DialogInput::Source;

  // What Live does with a choice (Live.cpp Menu).
  void Frame()
  {
    Omc::JoinPanel::Draw(true);
    const Choice choice = Omc::JoinPanel::Take().choice;
    if (choice == Choice::None)
      return;
    m_chosen.push_back(choice);
    if (choice == Choice::Cancel)
      Omc::JoinPanel::Ask();
    else if (choice == Choice::Find || choice == Choice::Retry)
      Search();
    else
      Omc::JoinPanel::Close();
  }
  void Sample(u16 buttons, Source source = Source::App)
  {
    GCPadStatus pad;
    pad.button = buttons;
    Orca::UX::DialogInput::Sample(source, 0, pad);
    Frame();
  }
  // Holds `button`. The app's page sends an empty pad every 100 ms beside whoever holds it, so one
  // read in six finds it up.
  void Hold(int ms, u16 button = PAD_BUTTON_A)
  {
    Sample(0);
    for (int at = 0; at < ms; at += 16)
    {
      if (at % 96 == 80)
        Sample(0);
      Sample(button);
      Sleep(16);
    }
    LetGo();
  }
  void LetGo()
  {
    for (int i = 0; i < 15; ++i)
    {
      Sample(0);
      Sleep(16);
    }
  }
  void Search()
  {
    Omc::JoinPanel::Wait({}, "Looking for an opponent...");
    Omc::JoinPanel::Draw(true);
  }
  void SearchForASecond()
  {
    m_chosen.clear();
    Omc::JoinPanel::Close();
    Search();
    PastTheFirstSecond();
  }
  static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

  std::vector<Choice> m_chosen;
};

TEST_F(OmcPlayOnlineOnePress, AHeldAOnCancelNeverFindsAMatch)
{
  for (const int ms : {60, 300, 2000})
  {
    SCOPED_TRACE(ms);
    SearchForASecond();
    Hold(ms);
    EXPECT_EQ(m_chosen, std::vector{Choice::Cancel});
    Hold(60);  // A press of its own.
    EXPECT_EQ(m_chosen, (std::vector{Choice::Cancel, Choice::Find}));
  }
}

TEST_F(OmcPlayOnlineOnePress, TwoReadsOfOnePressCancelOnce)
{
  SearchForASecond();
  Sample(0, Source::App);
  Sample(0, Source::Adapter);
  Sample(PAD_BUTTON_A, Source::App);
  Sleep(60);
  Sample(0, Source::App);
  Sleep(40);
  Sample(PAD_BUTTON_A, Source::Adapter);
  Sleep(60);
  Sample(0, Source::Adapter);
  EXPECT_EQ(m_chosen, std::vector{Choice::Cancel});
  LetGo();
  Sample(PAD_BUTTON_A, Source::Adapter);
  EXPECT_EQ(m_chosen, (std::vector{Choice::Cancel, Choice::Find}));
}

TEST_F(OmcPlayOnlineOnePress, AHeldAStopsAtEveryNewPage)
{
  // The search it started: its Cancel takes a pad after a second.
  Omc::JoinPanel::Ask();
  Hold(2000);
  EXPECT_EQ(m_chosen, std::vector{Choice::Find});

  m_chosen.clear();
  Omc::JoinPanel::AskRetry("Couldn't connect");
  PastTheFirstSecond();
  Hold(2000);
  EXPECT_EQ(m_chosen, std::vector{Choice::Retry});

  // A page that comes by itself while A is down.
  m_chosen.clear();
  Omc::JoinPanel::Close();
  Search();
  Sample(0);
  Sample(PAD_BUTTON_A);
  Omc::JoinPanel::Ask("No opponent found", "Close");
  Hold(2000);
  EXPECT_TRUE(m_chosen.empty());
  Hold(60);
  EXPECT_EQ(m_chosen, std::vector{Choice::Find});
}

// What is down as the box closes is not the game's until it is let go. `m_game` is what the game saw.
class OmcPlayOnlineHeldBack : public OmcPlayOnlineOnePress
{
protected:
  void TearDown() override
  {
    Orca::UX::StopControllerStream();
    ControlReference::SetInputGate(m_gate);
    OmcPlayOnlineOnePress::TearDown();
  }

  // One read of the app's pad: a match's, or with `m_menus` the game's menus'.
  void Read(const GCPadStatus& pad)
  {
    GCPadStatus game;
    if (m_menus)
    {
      ControlReference::SetInputGate(true);
      Orca::UX::Snapshot snapshot{.session = "held", .sequence = ++m_sequence, .held = true,
                                  .pads = {{.seat = 0}}};
      auto& app = snapshot.pads.front();
      app.pressed[0] = (pad.button & PAD_BUTTON_A) != 0;
      app.pressed[9] = (pad.button & PAD_BUTTON_START) != 0;
      Orca::UX::AcceptAppPads(snapshot);
      game = Omc::MenuPad(pad).value_or(GCPadStatus{});
    }
    else
    {
      game = Orca::UX::DialogInput::Filter(Source::App, 0, pad);
    }
    m_game |= Orca::UX::PadKeys::Down(game);
    Frame();
  }
  void Read(u16 buttons) { Read(GCPadStatus{.button = buttons}); }
  // `empties`: with the empty pad the app's page sends every 100 ms.
  void HoldFor(int ms, const GCPadStatus& pad, bool empties)
  {
    for (int at = 0; at < ms; at += 16)
    {
      Read(empties && at % 96 == 80 ? GCPadStatus{} : pad);
      Sleep(16);
    }
  }
  void Up()
  {
    HoldFor(240, {}, false);
    m_game = 0;
  }
  void GoToClose()
  {
    m_chosen.clear();
    Omc::JoinPanel::Close();
    Ended();
    Up();
    PastTheFirstSecond();
    Read(PAD_BUTTON_DOWN);
    Up();
  }

  const bool m_gate = ControlReference::GetInputGate();
  bool m_menus = false;
  u32 m_sequence = 0;
  u16 m_game = 0;
};

TEST_F(OmcPlayOnlineHeldBack, TheAOnCloseStaysOutOfTheGameUntilLetGo)
{
  for (const bool menus : {true, false})
  {
    for (const bool empties : {true, false})
    {
      for (const int ms : {60, 300, 2000})
      {
        SCOPED_TRACE(testing::Message() << ms << (menus ? " menus" : " match")
                                        << (empties ? " empties" : ""));
        m_menus = menus;
        GoToClose();
        HoldFor(ms, {.button = PAD_BUTTON_A}, empties);
        EXPECT_EQ(m_chosen, std::vector{Choice::Offline});
        EXPECT_FALSE(TE::Capturing());
        EXPECT_EQ(m_game, 0);
        Up();
        Read(PAD_BUTTON_A);
        EXPECT_EQ(m_game, PAD_BUTTON_A);
      }
    }
  }
}

// Closed by something else: a match found, or a page that goes away.
TEST_F(OmcPlayOnlineHeldBack, WhateverClosesTheBox)
{
  GCPadStatus stick;
  stick.stickX = 255;
  for (const GCPadStatus& pad :
       {GCPadStatus{.button = PAD_BUTTON_A}, GCPadStatus{.button = PAD_BUTTON_B},
        GCPadStatus{.button = PAD_BUTTON_START}, GCPadStatus{.button = PAD_TRIGGER_Z},
        GCPadStatus{.button = PAD_BUTTON_LEFT}, stick})
  {
    const u16 down = Orca::UX::PadKeys::Down(pad);
    SCOPED_TRACE(down);
    m_chosen.clear();
    Search();
    Up();
    HoldFor(64, pad, false);
    Omc::JoinPanel::Close();
    HoldFor(300, pad, true);
    EXPECT_TRUE(m_chosen.empty());
    EXPECT_EQ(m_game, 0);
    Up();
    Read(pad);
    EXPECT_EQ(m_game, down);
    Up();
  }
}

// The app sends a held key as the same line again: the first repeat after half a second, then 30 a
// second.
TEST_F(OmcPlayOnlineOnePress, AHeldKeyCancelsOnce)
{
  for (const auto& test : {std::pair{"key enter", Choice::Find},
                           std::pair{"key escape", Choice::Offline}})
  {
    const char* const line = test.first;
    SCOPED_TRACE(line);
    const auto key = [&] {
      EXPECT_TRUE(TE::AppLine(line));
      Frame();
    };
    SearchForASecond();
    key();
    Sleep(500);
    for (int i = 0; i < 45; ++i)
    {
      key();
      Sleep(33);
    }
    EXPECT_EQ(m_chosen, std::vector{Choice::Cancel});
    Sleep(300);
    key();
    EXPECT_EQ(m_chosen, (std::vector{Choice::Cancel, test.second}));
  }
}

TEST(OmcPlayOnline, DepartureReplacesKeepPlayingAndReleasesTheResultsPadOnClose)
{
  namespace Panel = Omc::JoinPanel;
  using namespace Orca::UX;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};
  ImGui::GetIO().IniFilename = nullptr;
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    Panel::Draw();
    ImGui::DestroyContext(context);
    StopControllerStream();
    ControlReference::SetInputGate(gate);
  });
  TE::ForgetPressesForTest();
  Panel::Arm();
  Panel::WaitForSearch();
  Panel::Close();  // Connected. The search started from the game is over.
  TE::SetPadToGame(false);  // ReachMenus
  Panel::Ask({}, "Keep playing", true);
  Panel::Draw(true);
  Panel::Ask("The other player left");
  EXPECT_TRUE(TE::PadCaptured());
  EXPECT_TRUE(Panel::WantsMappedA());

  // Feed the same pad to the menu and the game's input source, as in an app launch.
  ControlReference::SetInputGate(true);
  Snapshot snapshot{.session = "results", .held = true, .pads = {{.seat = 0}}};
  const auto sample = [&](int button) {
    auto& pad = snapshot.pads.front();
    pad.pressed.fill(false);
    if (button >= 0)
      pad.pressed[button] = true;
    ++snapshot.sequence;
    AcceptAppPads(snapshot);
    const auto seen = Omc::MenuPad(MapStandardPad(pad));
    EXPECT_TRUE(seen.has_value());
    return seen.value_or(GCPadStatus{}).button;
  };
  constexpr int RELEASE = -1, B = 2, A = 0, START = 9;
  sample(RELEASE);
  EXPECT_EQ(sample(A), 0);  // Mashing A through the results doesn't start a search.
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  std::this_thread::sleep_for(std::chrono::milliseconds(1050));
  sample(RELEASE);
  EXPECT_EQ(sample(A), 0);
  Panel::Draw(true);
  const auto first = Panel::Take();
  EXPECT_EQ(first.choice, Panel::Choice::Find);
  EXPECT_FALSE(first.from_game);
  sample(A);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  sample(RELEASE);
  EXPECT_EQ(sample(B), 0);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::Offline);
  Panel::Close();
  EXPECT_FALSE(Panel::WantsMappedA());
  EXPECT_FALSE(TE::Capturing());
  EXPECT_FALSE(TE::PadCaptured());
  EXPECT_EQ(sample(B), 0);  // The closing press stays hidden until release.
  sample(RELEASE);
  std::this_thread::sleep_for(TE::LET_GO + std::chrono::milliseconds(10));
  EXPECT_EQ(sample(B), PAD_BUTTON_B);
  EXPECT_EQ(sample(A), PAD_BUTTON_A);
  EXPECT_EQ(sample(START), PAD_BUTTON_START);
  EXPECT_TRUE(TE::Drain().empty());

  // The standalone panel must still take an X in the join code as text.
  Panel::Ask();
  EXPECT_FALSE(TE::Typing());
  TE::Press(TE::Key::Down, false);
  Panel::Draw();
  EXPECT_FALSE(Panel::WantsMappedA());
  EXPECT_TRUE(TE::Typing());  // So no controller read takes a mapped letter as A or B.
  TE::Press(TE::Key::Up, false);
  Panel::Draw();
  EXPECT_TRUE(Panel::WantsMappedA());
  EXPECT_FALSE(TE::Typing());
  TE::Press(TE::Key::Down, false);
  Panel::Draw();
  Panel::Ask("Signed out of YouGame");  // A new page opens on a button.
  EXPECT_FALSE(TE::Typing());
}

TEST(OrcaTextEntry, NothingQueuesWhileNotCapturing)
{
  TE::SetCapturing(false);
  TE::Press(TE::Key::Enter, false);
  TE::Type("abc");
  TE::TypeUtf16('x');
  EXPECT_FALSE(TE::Capturing());
  TE::SetCapturing(true);
  EXPECT_TRUE(TE::Drain().empty());
  TE::SetCapturing(false);
}

TEST(OrcaTextEntry, ClosingDropsWhatWasNotDrained)
{
  {
    Capture capture;
    TE::Type("secret");
  }
  Capture capture;
  EXPECT_TRUE(TE::Drain().empty());
}

TEST(OrcaTextEntry, KeysAndTextInOrder)
{
  Capture capture;
  TE::Type("a");
  TE::Press(TE::Key::Tab, true);
  TE::Type("b");
  const TE::Drained events = TE::Drain();
  ASSERT_EQ(events.size(), 3u);
  EXPECT_EQ(events[0].point, U'a');
  EXPECT_EQ(events[1].key, TE::Key::Tab);
  EXPECT_TRUE(events[1].shift);
  EXPECT_EQ(events[2].point, U'b');
  EXPECT_TRUE(TE::Drain().empty());
}

TEST(OrcaTextEntry, Utf8DecodesAndDropsWhatCantBeTyped)
{
  Capture capture;
  TE::Type("h\xC3\xA9\xE2\x82\xAC\xF0\x9F\x8E\xAE");  // h é € 🎮
  EXPECT_EQ(Typed(TE::Drain()), U"hé€\U0001F3AE");
  TE::Type("\x01\t\r\x7F");                // control characters
  TE::Type("\xC0\xAF");                    // overlong '/'
  TE::Type("\xED\xA0\x80");                // a surrogate
  TE::Type("\xEF\x9C\x80");                // U+F700, a macOS function key
  TE::Type("\xC2\x85");                    // C1 control
  TE::Type("\xE2\x82");                    // cut short
  EXPECT_EQ(Typed(TE::Drain()), U"");
  TE::Type("\xFFok");
  EXPECT_EQ(Typed(TE::Drain()), U"ok");
}

TEST(OrcaTextEntry, Utf16JoinsSurrogatePairs)
{
  Capture capture;
  TE::TypeUtf16(0xD83C);
  TE::TypeUtf16(0xDFAE);
  TE::TypeUtf16(0xDFAE);  // a low half alone
  TE::TypeUtf16(0x08);    // backspace's character
  TE::TypeUtf16(U'z');
  EXPECT_EQ(Typed(TE::Drain()), U"\U0001F3AEz");
}

TEST(OrcaTextEntry, PlatformKeys)
{
  EXPECT_EQ(TE::KeyFromWin32(0x09), TE::Key::Tab);
  EXPECT_EQ(TE::KeyFromWin32(0x0D), TE::Key::Enter);
  EXPECT_EQ(TE::KeyFromWin32(0x1B), TE::Key::Escape);
  EXPECT_EQ(TE::KeyFromWin32(0x08), TE::Key::Backspace);
  EXPECT_EQ(TE::KeyFromWin32('A'), TE::Key::NoKey);
  EXPECT_EQ(TE::KeyFromMac(0x30), TE::Key::Tab);
  EXPECT_EQ(TE::KeyFromMac(0x4C), TE::Key::Enter);
  EXPECT_EQ(TE::KeyFromMac(0x33), TE::Key::Backspace);
  EXPECT_EQ(TE::KeyFromMac(0x00), TE::Key::NoKey);  // A
  EXPECT_EQ(TE::KeyFromX11(0xFE20), TE::Key::Tab);
  EXPECT_EQ(TE::KeyFromX11(0xFF0D), TE::Key::Enter);
  EXPECT_EQ(TE::KeyFromX11(0xFF1B), TE::Key::Escape);
  EXPECT_EQ(TE::KeyFromX11('a'), TE::Key::NoKey);
}

TEST(OrcaTextEntry, FieldHoldsOneLineAndWipes)
{
  TE::Field<4> field;
  EXPECT_EQ(field.View(), "");
  field.Set("abcdef");
  EXPECT_EQ(field.View(), "abc");
  field.Set("x");
  EXPECT_EQ(field.View(), "x");
  EXPECT_EQ(field.text[1], '\0');
  field.Wipe();
  for (const char c : field.text)
    EXPECT_EQ(c, '\0');
}

// The platform loops' one gate: nothing is kept from the game unless a screen captures, and a
// release always reaches it.
TEST(OrcaTextEntry, SwallowsOnlyPressesWhileCapturing)
{
  static_assert(!TE::Swallows(false, false));
  EXPECT_FALSE(TE::Swallows(false, false));
  EXPECT_FALSE(TE::Swallows(false, true));
  EXPECT_FALSE(TE::Swallows(true, true));
  EXPECT_TRUE(TE::Swallows(true, false));
}

TEST(OrcaTextEntry, WipeBytesZeroesEveryByte)
{
  char bytes[9] = "password";
  TE::WipeBytes(bytes, sizeof(bytes));
  for (const char c : bytes)
    EXPECT_EQ(c, '\0');
  TE::WipeBytes(nullptr, 0);
}

namespace
{
bool Holds(const char* data, std::size_t size, std::string_view text)
{
  if (!data || size < text.size())
    return false;
  for (std::size_t i = 0; i + text.size() <= size; ++i)
  {
    if (std::memcmp(data + i, text.data(), text.size()) == 0)
      return true;
  }
  return false;
}

template <typename T>
bool Holds(const ImVector<T>& vector, std::string_view text)
{
  return Holds(reinterpret_cast<const char*>(vector.Data),
               static_cast<std::size_t>(vector.Capacity) * sizeof(T), text);
}

// One frame with the password field drawn through TextEntry::Input.
void PasswordFrame(TE::Field<32>& field, bool focus)
{
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(1280, 720);
  io.DeltaTime = 1.0f / 60;
  ImGui::NewFrame();
  ImGui::SetNextWindowPos(ImVec2(0, 0));
  ImGui::SetNextWindowSize(io.DisplaySize);
  ImGui::Begin("##orca-text-entry-test", nullptr, ImGuiWindowFlags_NoDecoration);
  TE::Input("##pw", field.text, sizeof(field.text), 10, 10, 400, 40, true, focus);
  ImGui::End();
  ImGui::Render();
}
}  // namespace

// What ImGui keeps of a typed password (the edit buffer, its revert copy, the undo record of
// deleted text, the last field's text) is zeroed, and the edit ends.
TEST(OrcaTextEntry, ForgetImGuiTextZeroesImGuisCopies)
{
  ImGuiContext* context = ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  const std::size_t failures = ImGuiAssertFailures();
  TE::Field<32> field;
  PasswordFrame(field, true);
  PasswordFrame(field, false);
  for (const char c : std::string_view("hunter22xy"))
    io.AddInputCharacter(static_cast<unsigned>(c));
  PasswordFrame(field, false);
  // Two backspaces: "xy" goes into the undo record.
  for (int i = 0; i < 2; ++i)
  {
    io.AddKeyEvent(ImGuiKey_Backspace, true);
    PasswordFrame(field, false);
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    PasswordFrame(field, false);
  }
  ImGuiContext& g = *context;
  ASSERT_EQ(field.View(), "hunter22");
  ASSERT_NE(g.ActiveId, 0u);
  ASSERT_EQ(g.InputTextState.ID, g.ActiveId);
  ASSERT_TRUE(Holds(g.InputTextState.TextA, "hunter22"));
  ASSERT_TRUE(g.InputTextState.Stb);
  const ImStb::StbUndoState& undo = g.InputTextState.Stb->undostate;
  ASSERT_GT(undo.undo_point, 0);

  TE::ForgetImGuiText();
  EXPECT_EQ(g.ActiveId, 0u);
  EXPECT_EQ(g.InputTextState.ID, 0u);
  EXPECT_FALSE(Holds(g.InputTextState.TextA, "hunter"));
  EXPECT_FALSE(Holds(g.InputTextState.TextToRevertTo, "hunter"));
  EXPECT_FALSE(Holds(g.InputTextDeactivatedState.TextA, "hunter"));
  for (const char c : undo.undo_char)
    EXPECT_EQ(c, '\0');
  EXPECT_EQ(undo.undo_point, 0);
  EXPECT_EQ(undo.redo_point, IMSTB_TEXTEDIT_UNDOSTATECOUNT);

  // The next frames read the field's own buffer again: wiped, the box is empty.
  field.Wipe();
  PasswordFrame(field, true);
  PasswordFrame(field, false);
  EXPECT_EQ(field.View(), "");
  EXPECT_FALSE(Holds(g.InputTextState.TextA, "hunter"));
  EXPECT_EQ(ImGuiAssertFailures(), failures);
  ImGui::DestroyContext(context);
}

namespace
{
std::string Hex(std::string_view bytes)
{
  static constexpr char DIGITS[] = "0123456789abcdef";
  std::string hex;
  for (const char c : bytes)
  {
    const auto b = static_cast<unsigned char>(c);
    hex += DIGITS[b >> 4];
    hex += DIGITS[b & 15];
  }
  return hex;
}

std::vector<TE::Key> KeysOf(const TE::Drained& events)
{
  std::vector<TE::Key> keys;
  for (const TE::Event& event : events)
  {
    if (event.key != TE::Key::NoKey)
      keys.push_back(event.key);
  }
  return keys;
}
}  // namespace

TEST(OrcaTextEntryApp, TextLinesTypeTheirUtf8)
{
  Capture capture;
  EXPECT_TRUE(TE::AppLine("text " + Hex("hunter2")));
  EXPECT_TRUE(TE::AppLine("text " + Hex("\xc3\xa9 \xf0\x9f\x98\x80")));  // a paste: spaces and any character
  EXPECT_EQ(Typed(TE::Drain()), U"hunter2\u00e9 \U0001F600");
}

TEST(OrcaTextEntryApp, KeyLinesPressTheirKey)
{
  Capture capture;
  for (const char* name : {"tab", "enter", "escape", "backspace", "delete", "left", "right", "up",
                           "down", "home", "end"})
    EXPECT_TRUE(TE::AppLine(std::string("key ") + name));
  EXPECT_TRUE(TE::AppLine("key tab shift"));
  const TE::Drained events = TE::Drain();
  EXPECT_EQ(KeysOf(events),
            (std::vector<TE::Key>{TE::Key::Tab, TE::Key::Enter, TE::Key::Escape,
                                  TE::Key::Backspace, TE::Key::Delete, TE::Key::Left,
                                  TE::Key::Right, TE::Key::Up, TE::Key::Down, TE::Key::Home,
                                  TE::Key::End, TE::Key::Tab}));
  ASSERT_EQ(events.size(), 12u);
  EXPECT_FALSE(events[0].shift);
  EXPECT_TRUE(events[11].shift);
}

TEST(OrcaTextEntryApp, EmbedAnnouncesBootCaptureAndLaterChangesOnly)
{
  static std::vector<std::string> lines;
  lines.clear();
  TE::SetCapturing(true);
  TE::SetAppWriter([](const std::string& line) { lines.push_back(line); });
  TE::SetCapturing(true);
  TE::AppLine("text 61");
  TE::SetCapturing(false);
  TE::SetCapturing(false);
  TE::SetCapturing(true);
  TE::SetCapturing(false);
  TE::SetAppWriter(nullptr);
  EXPECT_EQ(lines, (std::vector<std::string>{"orca text on", "orca text off", "orca text on",
                                            "orca text off"}));
}

TEST(OrcaTextEntryApp, FormKeepsPastedTextSeparateAcrossFocusAndSubmit)
{
  Capture capture;
  TE::AppLine("text 6162");
  TE::AppLine("key tab");
  TE::AppLine("text 6364");
  TE::PressFromPad(TE::Key::Enter);
  EXPECT_EQ(Typed(TE::Drain(TE::Batch::FormEdit)), U"ab");
  EXPECT_EQ(KeysOf(TE::Drain(TE::Batch::FormEdit)), std::vector{TE::Key::Tab});
  EXPECT_EQ(Typed(TE::Drain(TE::Batch::FormEdit)), U"cd");
  EXPECT_EQ(KeysOf(TE::Drain(TE::Batch::FormEdit)), std::vector{TE::Key::Enter});
  EXPECT_TRUE(TE::Drain().empty());
}

TEST(OrcaTextEntryApp, MalformedLinesAreTakenAndDropped)
{
  Capture capture;
  // Each is the app's (true: nobody else gets it), and none types or presses anything.
  for (const std::string line :
       {std::string("text "), std::string("text 6"), std::string("text 6G"),
        std::string("text 4A"), std::string("text 61 62"),
        "text " + std::string((TE::MAX_APP_TEXT + 1) * 2, 'a'), std::string("key "),
        std::string("key f1"), std::string("key TAB"), std::string("key tab ctrl"),
        std::string("key tab shift ")})
    EXPECT_TRUE(TE::AppLine(line)) << line;
  EXPECT_TRUE(TE::Drain().empty());
  // The longest one taken still types.
  EXPECT_TRUE(TE::AppLine("text " + std::string(TE::MAX_APP_TEXT * 2, '6')));
  EXPECT_EQ(TE::Drain().size(), 256u);  // the queue's own limit
}

TEST(OrcaTextEntryApp, NothingIsTypedWithNoScreenOpen)
{
  TE::SetCapturing(false);
  EXPECT_TRUE(TE::AppLine("text " + Hex("secret")));
  EXPECT_TRUE(TE::AppLine("key enter"));
  Capture capture;
  EXPECT_TRUE(TE::Drain().empty());
}

TEST(OrcaTextEntryApp, OtherLinesAreNotTheirs)
{
  for (const char* line : {"show", "quit", "rect 1 2 3 4", "texts", "keys tab", "text", "key",
                           "yg {\"push\":{}}", " text 61"})
    EXPECT_FALSE(TE::AppLine(line)) << line;
}

namespace
{
struct Fed
{
  float x, y;
  unsigned buttons;
};
std::vector<Fed> s_fed;
void Sink(float x, float y, unsigned buttons)
{
  s_fed.push_back({x, y, buttons});
}
struct MouseSink
{
  MouseSink()
  {
    s_fed.clear();
    TE::SetMouseSinkForTest(Sink);
  }
  ~MouseSink() { TE::SetMouseSinkForTest(nullptr); }
};
}  // namespace

// The window's mouse reaches the overlay only while a screen captures, and is let go once after.
TEST(OrcaTextEntry, TheMouseReachesTheOverlayOnlyWhileCapturing)
{
  MouseSink sink;
  TE::Mouse(10, 20, 1);
  EXPECT_TRUE(s_fed.empty());
  {
    Capture capture;
    TE::Mouse(10, 20, 1);
    TE::Mouse(11, 21, 0);
  }
  TE::Mouse(12, 22, 1);
  TE::Mouse(13, 23, 1);
  ASSERT_EQ(s_fed.size(), 3u);
  EXPECT_EQ(s_fed[0].x, 10);
  EXPECT_EQ(s_fed[0].y, 20);
  EXPECT_EQ(s_fed[0].buttons, 1u);
  EXPECT_EQ(s_fed[1].buttons, 0u);
  // The release after capturing ended: off the window, nothing held.
  EXPECT_EQ(s_fed[2].x, -1);
  EXPECT_EQ(s_fed[2].y, -1);
  EXPECT_EQ(s_fed[2].buttons, 0u);
}

// While the page's menu is open a left press on the picture outside the open screen's panel is an
// Escape marked `outside`; on the panel, with no panel laid out, or with no screen open, nothing.
TEST(OrcaTextEntry, APressOutsideThePanelIsAnEscape)
{
  EXPECT_FALSE(TE::PressOutside(10, 10));
  {
    Capture capture;
    EXPECT_FALSE(TE::PressOutside(10, 10));  // No panel yet (Brawl Online's own screens set none).
    TE::SetFormRect(40, 30, 160, 130);
    EXPECT_FALSE(TE::PressOutside(50, 50));
    EXPECT_FALSE(TE::PressOutside(40, 30));
    EXPECT_TRUE(TE::Drain().empty());
    EXPECT_TRUE(TE::PressOutside(160, 50));
    EXPECT_TRUE(TE::PressOutside(10, 129));
    TE::Press(TE::Key::Escape, false);
    const TE::Drained events = TE::Drain();
    ASSERT_EQ(events.size(), 3u);
    for (std::size_t i = 0; i < events.size(); ++i)
    {
      EXPECT_EQ(events[i].key, TE::Key::Escape);
      EXPECT_EQ(events[i].outside, i < 2) << i;
      EXPECT_FALSE(events[i].pad);
    }
  }
  EXPECT_FALSE(TE::PressOutside(10, 10));
}

// The same press over the join panel: it closes an Ask page or the lobby's wait, as Escape does,
// and never cancels a search or a hosted game.
TEST(OmcPlayOnline, AClickOutsideClosesTheAskPageButNeverCancelsAWait)
{
  namespace Panel = Omc::JoinPanel;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};
  ImGui::GetIO().IniFilename = nullptr;
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    Panel::Draw();
    ImGui::DestroyContext(context);
  });
  const auto outside = [] {
    TE::SetFormRect(40, 30, 160, 130);  // Nothing is laid out with no display.
    EXPECT_TRUE(TE::PressOutside(10, 10));
    Panel::Draw();
    return Panel::Take().choice;
  };
  const auto inside = [] {
    TE::SetFormRect(40, 30, 160, 130);
    EXPECT_FALSE(TE::PressOutside(50, 50));
    Panel::Draw();
    return Panel::Take().choice;
  };
  TE::ForgetPressesForTest();
  Panel::Ask("The other player left.", "Keep playing", false);
  EXPECT_EQ(inside(), Panel::Choice::None);
  EXPECT_EQ(outside(), Panel::Choice::Offline);
  Panel::Close();
  Panel::Draw();
  Panel::Wait({}, "Looking for an opponent...", false);
  EXPECT_EQ(outside(), Panel::Choice::None);
  TE::Press(TE::Key::Escape, false);  // The keyboard's Escape still cancels.
  Panel::Draw();
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::Cancel);
  Panel::Close();
  Panel::Draw();
  Panel::Wait("ABCD-1234", {}, false);
  EXPECT_EQ(outside(), Panel::Choice::None);
  Panel::Close();
  Panel::Draw();
  Panel::WaitLobby("Waiting for the other player...");
  EXPECT_EQ(outside(), Panel::Choice::Offline);
}

// The panel counts as a hit only while a screen captures, and is forgotten when it stops.
TEST(OrcaTextEntry, TheFormIsAHitOnlyWhileCapturing)
{
  {
    Capture capture;
    EXPECT_FALSE(TE::OverForm(50, 50));
    TE::SetFormRect(40, 30, 160, 130);
    EXPECT_TRUE(TE::OverForm(50, 50));
    EXPECT_TRUE(TE::OverForm(40, 30));
    EXPECT_FALSE(TE::OverForm(160, 50));
    EXPECT_FALSE(TE::OverForm(50, 130));
    EXPECT_FALSE(TE::OverForm(10, 50));
  }
  EXPECT_FALSE(TE::OverForm(50, 50));
  {
    Capture capture;
    EXPECT_FALSE(TE::OverForm(50, 50));
  }
}
