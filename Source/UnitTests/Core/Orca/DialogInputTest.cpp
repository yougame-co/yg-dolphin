// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// The input every Orca screen shares (UX/DialogInput.h): the controller, whichever source the game
// reads it from, and the mouse, the same way on the join panel's pages and Brawl Online's opt-in.

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <imgui.h>

#include "Common/ScopeGuard.h"
#include "Core/HW/GCPadEmu.h"
#include "Core/Omc/JoinPanel.h"
#include "Core/Orca/UX/BrawlOnlineOptIn.h"
#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/Orca/UX/ControllerSource.h"
#include "Core/Orca/UX/Controllers.h"
#include "Core/Orca/UX/DialogInput.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/TextEntry.h"
#include "InputCommon/ControlReference/ControlReference.h"
#include "InputCommon/ControlReference/ExpressionParser.h"
#include "InputCommon/ControllerEmu/Control/Control.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"

namespace TE = Orca::UX::TextEntry;
namespace Dialog = Orca::UX::DialogInput;
using Dialog::Source;
using Keys = std::vector<TE::Key>;

namespace
{
GCPadStatus Pad(u16 buttons = 0, int stick_x = 0, int stick_y = 0)
{
  GCPadStatus pad;
  pad.button = buttons;
  pad.stickX = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_X + stick_x);
  pad.stickY = static_cast<u8>(GCPadStatus::MAIN_STICK_CENTER_Y + stick_y);
  return pad;
}

// Long enough up for the next press to be a new one.
void LetGo()
{
  std::this_thread::sleep_for(TE::LET_GO + std::chrono::milliseconds(10));
}

// A screen holding the pads, every controller forgotten before and after.
struct Screen
{
  Screen()
  {
    Dialog::ResetForTest();
    TE::SetCapturing(true);
  }
  ~Screen()
  {
    TE::SetCapturing(false);
    Dialog::ResetForTest();
  }
};

Keys Drained()
{
  Keys keys;
  for (const TE::Event& event : TE::Drain())
  {
    EXPECT_TRUE(event.pad);
    keys.push_back(event.key);
  }
  return keys;
}

constexpr Source SOURCES[] = {Source::Script, Source::App, Source::Adapter, Source::Standard};

// Two models can both be SDL device 0. A wildcard binding picks the first.
struct TestDevice final : ciface::Core::Device
{
  struct Button final : Input
  {
    explicit Button(const char* name_) : name(name_) {}
    std::string GetName() const override { return name; }
    std::string GetShortcutKey() const override { return name == "RETURN" ? "Enter" : ""; }
    ControlState GetState() const override { return down ? 1.0 : 0.0; }
    std::string name;
    bool down = false;
  };

  TestDevice(const char* model, const char* key) : name(model), button(new Button(key))
  {
    AddInput(button);
  }
  std::string GetSource() const override { return name == "Keyboard" ? "DInput" : "SDL"; }
  std::string GetName() const override { return name; }
  std::string name;
  Button* button;
};

struct TestDevices final : ciface::Core::DeviceContainer
{
  GCPad pad{0};
  ControllerEmu::ControlGroup& buttons = *pad.GetGroup(PadGroup::Buttons);

  TestDevice::Button& Add(const char* model, const char* key)
  {
    auto device = std::make_shared<TestDevice>(model, key);
    m_devices.push_back(device);
    return *device->button;
  }

  void BindA(const char* expression)
  {
    buttons.SetControlExpression(0, expression);
    const ciface::Core::DeviceQualifier keyboard("DInput", 0, "Keyboard");
    ciface::ExpressionParser::ControlEnvironment::VariableContainer vars;
    ciface::ExpressionParser::ControlEnvironment env(*this, keyboard, vars);
    buttons.UpdateReferences(env);
  }

  u16 Sample(bool allow_keyboard = true)
  {
    return Dialog::Sample(Source::Standard, 0,
                          Dialog::StandardPad(0, &buttons, *this, allow_keyboard));
  }
};

// An ImGui context with a display and the default font, for screens that draw.
struct Overlay
{
  Overlay()
  {
    context = ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1280, 720};
    io.IniFilename = nullptr;
    io.BackendFlags |=
        ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
    io.Fonts->AddFontDefault();
  }
  ~Overlay() { ImGui::DestroyContext(context); }
  // One frame with the pointer at (x, y) and the left button `down`, drawing `draw`.
  template <typename Draw>
  void Frame(float x, float y, bool down, const Draw& draw)
  {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(x, y);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
    ImGui::NewFrame();
    Orca::UX::Kit::BeginFrame();
    draw();
    ImGui::Render();
  }
  ImGuiContext* context;
};
}  // namespace

// On every controller the game may read: A confirms (Enter), B goes back (Escape), and the D-pad or
// the main stick move the focus (the arrows), each a key of the open screen once per press.
TEST(OrcaUXDialogInput, AConfirmsBGoesBackAndTheDPadOrStickMoveTheFocus)
{
  for (const Source source : SOURCES)
  {
    SCOPED_TRACE(static_cast<int>(source));
    Screen screen;
    Dialog::Sample(source, 0, Pad());  // Opened with nothing down.
    for (const GCPadStatus& pad :
         {Pad(PAD_BUTTON_A), Pad(), Pad(PAD_BUTTON_B), Pad(), Pad(PAD_BUTTON_DOWN), Pad(),
          Pad(PAD_BUTTON_UP), Pad(), Pad(PAD_BUTTON_LEFT), Pad(), Pad(PAD_BUTTON_RIGHT), Pad(),
          Pad(0, 0, -100), Pad(), Pad(0, 100, 0), Pad()})
    {
      Dialog::Sample(source, 0, pad);
    }
    EXPECT_EQ(Drained(), (Keys{TE::Key::Enter, TE::Key::Escape, TE::Key::Down, TE::Key::Up,
                               TE::Key::Left, TE::Key::Right, TE::Key::Down, TE::Key::Right}));
  }
}

// Edge-triggered: a press counts once however many reads see it (a frame read, the menu's SI read
// and the stall watcher all read the same pad), and a held button never repeats.
TEST(OrcaUXDialogInput, APressCountsOnceHoweverManyReadsSeeIt)
{
  Screen screen;
  Dialog::Sample(Source::App, 0, Pad());
  for (int read = 0; read < 5; ++read)
    Dialog::Sample(Source::App, 0, Pad(PAD_BUTTON_A));
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
  // Each controller is its own: the adapter's A while the app's is still held is a new press.
  Dialog::Sample(Source::Adapter, 1, Pad());
  Dialog::Sample(Source::Adapter, 1, Pad(PAD_BUTTON_A));
  Dialog::Sample(Source::App, 0, Pad(PAD_BUTTON_A));
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
}

// A button already down when the screen opens (A mashed through the results) waits for a release.
TEST(OrcaUXDialogInput, AButtonHeldAsTheScreenOpensWaitsForARelease)
{
  Dialog::ResetForTest();
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A));
  Screen screen;
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A));
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A));
  EXPECT_TRUE(TE::Drain().empty());
  Dialog::Sample(Source::Standard, 0, Pad());
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A));
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
}

// While a screen holds the pads the game gets every controller neutral; one that leaves the pads to
// the game (a waiting page over the game's own question) passes them through.
TEST(OrcaUXDialogInput, NothingReachesTheGameWhileAScreenHoldsThePads)
{
  Screen screen;
  GCPadStatus pressed = Pad(PAD_BUTTON_A | PAD_BUTTON_START | PAD_TRIGGER_L, 90, -90);
  pressed.triggerLeft = 200;
  pressed.substickX = 10;
  for (const Source source : SOURCES)
  {
    SCOPED_TRACE(static_cast<int>(source));
    EXPECT_EQ(Dialog::Sample(source, 0, pressed), Dialog::EVERY_BUTTON);
    const GCPadStatus game = Dialog::Filter(source, 0, pressed);
    EXPECT_EQ(game.button, 0);
    EXPECT_EQ(game.stickX, u8{GCPadStatus::MAIN_STICK_CENTER_X});
    EXPECT_EQ(game.stickY, u8{GCPadStatus::MAIN_STICK_CENTER_Y});
    EXPECT_EQ(game.substickX, u8{GCPadStatus::C_STICK_CENTER_X});
    EXPECT_EQ(game.triggerLeft, 0);
    EXPECT_TRUE(game.isConnected);
    EXPECT_EQ(Dialog::Hidden(source, 0), Dialog::EVERY_BUTTON);
  }
  GCPadStatus unplugged = pressed;
  unplugged.isConnected = false;
  EXPECT_FALSE(Dialog::Filter(Source::Adapter, 2, unplugged).isConnected);
  TE::Drain();

  TE::SetPadToGame(true);
  // Still down from before the game got the pads: not until let go.
  const GCPadStatus held = Dialog::Filter(Source::Standard, 0, pressed);
  EXPECT_EQ(held.button, 0);
  EXPECT_EQ(held.stickX, u8{GCPadStatus::MAIN_STICK_CENTER_X});
  EXPECT_EQ(held.stickY, u8{GCPadStatus::MAIN_STICK_CENTER_Y});
  EXPECT_EQ(held.substickX, pressed.substickX);
  Dialog::Sample(Source::Standard, 0, Pad());
  LetGo();
  const GCPadStatus again = Dialog::Filter(Source::Standard, 0, pressed);
  EXPECT_EQ(again.button, pressed.button);
  EXPECT_EQ(again.stickX, pressed.stickX);
  Dialog::Sample(Source::Standard, 0, Pad());
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A));
  EXPECT_TRUE(TE::Drain().empty());  // Its A is the game's.
}

// The A that confirmed the screen is still down when it closes: the game never sees it until it is
// let go, then the next press is the game's. Buttons the screen never took pass at once.
TEST(OrcaUXDialogInput, TheConfirmingAStaysLatchedUntilLetGo)
{
  for (const Source source : SOURCES)
  {
    SCOPED_TRACE(static_cast<int>(source));
    {
      Screen screen;
      Dialog::Sample(source, 0, Pad());
      Dialog::Sample(source, 0, Pad(PAD_BUTTON_A));
      EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
      TE::SetCapturing(false);  // The screen closes on that press.
      // Before any read after the close, the latch already stands.
      EXPECT_EQ(Dialog::Hidden(source, 0), PAD_BUTTON_A);
      EXPECT_TRUE(Dialog::Wanted(source, 0));
      EXPECT_EQ(Dialog::Filter(source, 0, Pad(PAD_BUTTON_A | PAD_BUTTON_X)).button, PAD_BUTTON_X);
      EXPECT_EQ(Dialog::Filter(source, 0, Pad(PAD_BUTTON_A)).button, 0);
      EXPECT_EQ(Dialog::ForGame(Pad(PAD_BUTTON_A | PAD_BUTTON_Y),
                                Dialog::Sample(source, 0, Pad(PAD_BUTTON_A)))
                    .button,
                PAD_BUTTON_Y);
      EXPECT_EQ(Dialog::Filter(source, 0, Pad()).button, 0);
      LetGo();
      EXPECT_EQ(Dialog::Filter(source, 0, Pad()).button, 0);
      EXPECT_FALSE(Dialog::Wanted(source, 0));
      EXPECT_EQ(Dialog::Filter(source, 0, Pad(PAD_BUTTON_A)).button, PAD_BUTTON_A);
      EXPECT_TRUE(TE::Drain().empty());
    }
  }
}

// A press made while the player is in another window never counts, not even once they are back
// with it still held; the next one does.
TEST(OrcaUXDialogInput, APressMadeInAnotherWindowNeverCounts)
{
  Screen screen;
  Dialog::Sample(Source::Standard, 0, Pad(), false);
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A), false);
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A), true);
  EXPECT_TRUE(TE::Drain().empty());
  Dialog::Sample(Source::Standard, 0, Pad(), true);
  Dialog::Sample(Source::Standard, 0, Pad(PAD_BUTTON_A), true);
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
}

// Dolphin's own controller for the screens: the player's A and B are read through the closed
// input gate (restored after), never other buttons; nothing of it while a field is typed into.
TEST(OrcaUXDialogInput, TheMappedAAndBReachTheScreenThroughTheClosedGate)
{
  GCPad pad(0);
  auto& buttons = *pad.GetGroup(PadGroup::Buttons);
  const bool gate = ControlReference::GetInputGate();
  const Common::ScopeGuard restore([gate] { ControlReference::SetInputGate(gate); });
  for (const auto& c : buttons.controls)
  {
    if (c->name == GCPad::A_BUTTON || c->name == GCPad::X_BUTTON)
      c->control_ref->SetExpression("1.0");
  }
  ControlReference::SetInputGate(false);
  EXPECT_EQ(Dialog::MappedButtons(buttons), PAD_BUTTON_A);
  EXPECT_FALSE(ControlReference::GetInputGate());

  // No gamepad and no focus here (the test host has neither): StandardPad is at rest.
  const GCPadStatus standard = Dialog::StandardPad(0).pad;
  EXPECT_EQ(standard.button, 0);
  EXPECT_EQ(standard.stickX, u8{GCPadStatus::MAIN_STICK_CENTER_X});
  EXPECT_EQ(standard.stickY, u8{GCPadStatus::MAIN_STICK_CENTER_Y});

  // A text field with the focus: its letters type, and no screen is typing once capture ends.
  EXPECT_FALSE(TE::Typing());
  TE::SetCapturing(true);
  TE::SetTyping(true);
  EXPECT_TRUE(TE::Typing());
  TE::SetCapturing(false);
  EXPECT_FALSE(TE::Typing());
  TE::SetCapturing(true);
  EXPECT_FALSE(TE::Typing());
  TE::SetCapturing(false);
}

TEST(OrcaUXDialogInput, MappedEastConfirmsAndAnUnmappedPadsEastStillCancels)
{
  Screen screen;
  TestDevices devices;
  auto& mapped = devices.Add("Switch Pro", "Button B");
  auto& other = devices.Add("Other", "Button B");
  devices.BindA("`SDL/0/*:Button B`");
  devices.Sample();
  mapped.down = true;
  devices.Sample();
  devices.Sample(false);  // Focusing a field must not turn the same held button into Escape.
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
  mapped.down = false;
  devices.Sample();
  other.down = true;
  devices.Sample();
  EXPECT_EQ(Drained(), Keys{TE::Key::Escape});
}

TEST(OrcaUXDialogInput, MappedReturnEntersOnceAndStaysHiddenAfterClose)
{
  Screen screen;
  TestDevices devices;
  auto& key = devices.Add("Keyboard", "RETURN");
  auto& east = devices.Add("Switch Pro", "Button B");
  devices.BindA("RETURN | `SDL/0/*:Button B`");
  devices.Sample();
  east.down = true;
  devices.Sample();
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
  east.down = false;
  devices.Sample();
  key.down = true;
  devices.Sample();  // A poll can beat the window event.
  TE::Press(TE::Key::Enter, false);
  devices.Sample();
  const auto events = TE::Drain();
  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].key, TE::Key::Enter);
  EXPECT_FALSE(events[0].pad);
  TE::SetCapturing(false);
  EXPECT_EQ(devices.Sample(), PAD_BUTTON_A);
  key.down = false;
  devices.Sample();
  LetGo();
  EXPECT_EQ(devices.Sample(), 0);
}

TEST(OrcaUXDialogInput, ARemappedDirectionDoesNotAlsoMoveFocus)
{
  Screen screen;
  TestDevices devices;
  auto& up = devices.Add("Pad", "Pad N");
  devices.BindA("`SDL/0/*:Pad N`");
  devices.Sample();
  up.down = true;
  devices.Sample();
  EXPECT_EQ(Drained(), Keys{TE::Key::Enter});
}

// The mouse on an item: a click activates it, the pointer moving onto it moves the focus there,
// and a pointer resting on it does nothing (the D-pad keeps what it chose).
TEST(OrcaUXDialogInput, AClickActivatesAndAMoveOntoAnItemFocusesIt)
{
  Overlay overlay;
  std::vector<Dialog::Pointer> seen;
  const auto frame = [&](float x, float y, bool down) {
    overlay.Frame(x, y, down, [&] {
      ImGui::SetNextWindowPos(ImVec2(0, 0));
      ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
      ImGui::Begin("##dialog-input-test", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground);
      seen.push_back(Dialog::PointerOn(100, 100, 200, 140));
      ImGui::End();
    });
  };
  using P = Dialog::Pointer;
  frame(150, 120, false);  // The pointer appears over it: no move yet.
  frame(150, 120, false);  // Resting.
  frame(160, 121, false);  // Moved on it.
  frame(160, 121, true);   // Pressed.
  frame(160, 121, true);   // Held: one click.
  frame(160, 121, false);
  frame(20, 20, false);   // Moved off.
  frame(20, 20, true);    // A click elsewhere.
  frame(20, 20, false);
  frame(199, 139, false);  // Onto its last pixel.
  frame(200, 140, false);  // Just past it.
  EXPECT_EQ(seen, (std::vector<P>{P::None, P::None, P::Hover, P::Click, P::None, P::None, P::None,
                                   P::None, P::None, P::Hover, P::None}));
}

// The join panel's Ask page ("Play online" with an opponent): every controller presses it, the
// pointer moves its focus and a click presses a button, and a click outside the panel with no
// page's menu open does nothing.
TEST(OrcaUXDialogInput, TheJoinPanelAnswersEveryControllerAndTheMouse)
{
  namespace Panel = Omc::JoinPanel;
  using Panel::Choice;
  Overlay overlay;
  Dialog::ResetForTest();
  // A controller in the app's stream, so the panel has no "No controller found" line to measure.
  Orca::UX::AcceptAppPads(Orca::UX::Snapshot{
      .session = "dialog-input", .sequence = 1, .held = true, .pads = {{.seat = 0}}});
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    overlay.Frame(-1, -1, false, [] { Panel::Draw(true); });
    Orca::UX::StopControllerStream();
    Dialog::ResetForTest();
  });
  float x = -1, y = -1;
  const auto draw = [&](bool down = false) {
    overlay.Frame(x, y, down, [] { Panel::Draw(true); });
    return Panel::Take().choice;
  };

  for (const Source source : SOURCES)
  {
    SCOPED_TRACE(static_cast<int>(source));
    TE::ForgetPressesForTest();
    Panel::Ask({}, "Keep playing", true);  // Find a match, Leave, Keep playing; on Keep playing.
    const auto press = [&](u16 button) {
      Dialog::Sample(source, 0, Pad(button));
      Dialog::Sample(source, 0, Pad());
      return draw();
    };
    Dialog::Sample(source, 0, Pad());
    EXPECT_EQ(press(PAD_BUTTON_A), Choice::Offline);  // A: the focused item.
    EXPECT_EQ(press(PAD_BUTTON_UP), Choice::None);
    EXPECT_EQ(press(PAD_BUTTON_A), Choice::Leave);
    EXPECT_EQ(press(PAD_BUTTON_UP), Choice::None);
    EXPECT_EQ(press(PAD_BUTTON_A), Choice::Find);
    EXPECT_EQ(press(PAD_BUTTON_B), Choice::Offline);  // B: back to the game.
    EXPECT_EQ(press(PAD_BUTTON_DOWN), Choice::None);
    EXPECT_EQ(press(PAD_BUTTON_A), Choice::Leave);
    Panel::Close();
    draw();
  }

  // The mouse: down the middle of the panel, each button the pointer moves onto takes the focus.
  Panel::Ask({}, "Keep playing", true);
  x = 640;
  std::vector<Choice> focused;
  std::optional<float> on_find;
  for (y = 0; y < 720; y += 2)
  {
    draw();
    TE::Press(TE::Key::Enter, false);  // Which item has the focus now?
    const Choice choice = draw();
    if (focused.empty() || focused.back() != choice)
      focused.push_back(choice);
    if (choice == Choice::Find && !on_find)
      on_find = y;
  }
  EXPECT_EQ(focused, (std::vector<Choice>{Choice::Offline, Choice::Find, Choice::Leave,
                                          Choice::Offline}));
  ASSERT_TRUE(on_find.has_value());
  // A click on a button presses it at once; outside the panel it presses nothing.
  y = *on_find;
  draw();
  EXPECT_EQ(draw(true), Choice::Find);
  EXPECT_EQ(draw(false), Choice::None);
  x = 5;
  y = 5;
  draw();
  EXPECT_EQ(draw(true), Choice::None);
  EXPECT_EQ(draw(false), Choice::None);
  EXPECT_TRUE(TE::Capturing());
}

// The app hands a keyboard's letters over as text while a screen is open. On an online page Z is
// the player's A and C their B. In a text field, and on every other screen, they stay letters.
TEST(OrcaUXDialogInput, TheAppsZConfirmsAndCGoesBackOnlyOnAnOnlinePage)
{
  const auto feed = [](std::string_view line) {
    EXPECT_TRUE(TE::AppLine(line));
    const auto events = TE::Drain();
    EXPECT_EQ(events.size(), 1u) << line;
    return events.empty() ? TE::Event{} : events.front();
  };
  Screen screen;
  TE::SetCapturing(true, true);
  EXPECT_EQ(feed("text 7a").key, TE::Key::Enter);
  EXPECT_EQ(feed("text 63").key, TE::Key::Escape);
  EXPECT_EQ(feed("text 78").point, U'x');

  TE::SetTyping(true);
  const auto typed = feed("text 63");
  EXPECT_EQ(typed.key, TE::Key::NoKey);
  EXPECT_EQ(typed.point, U'c');
  TE::SetCapturing(false);

  TE::SetCapturing(true);
  EXPECT_EQ(feed("text 63").point, U'c');
}

// The code board's ways out: Escape, Up to Back and Enter, a controller's B, and a click on Back. A
// keyboard's B is a letter of the code there.
TEST(OrcaUXDialogInput, TheCodeBoardCanBeLeftByKeyboardControllerAndMouse)
{
  namespace Panel = Omc::JoinPanel;
  Overlay overlay;
  Dialog::ResetForTest();
  Orca::UX::AcceptAppPads(Orca::UX::Snapshot{
      .session = "code-board", .sequence = 1, .held = true, .pads = {{.seat = 0}}});
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    overlay.Frame(-1, -1, false, [] { Panel::Draw(true); });
    Orca::UX::StopControllerStream();
    Dialog::ResetForTest();
  });
  float x = -1, y = -1;
  const auto draw = [&](bool down = false) {
    overlay.Frame(x, y, down, [] { Panel::Draw(true); });
    EXPECT_EQ(Panel::Take().choice, Panel::Choice::None);
  };
  const auto open = [&] {
    Panel::Close();
    draw();
    TE::ForgetPressesForTest();
    Panel::EnterRoomCode();
    draw();
    TE::Type("BCD");
    draw();
    ASSERT_EQ(Panel::CodeForTests(), "BCD");
  };
  const auto key = [&](TE::Key pressed) {
    TE::Press(pressed, false);
    draw();
  };

  open();
  key(TE::Key::Escape);
  EXPECT_EQ(Panel::CodeForTests(), "");

  open();
  key(TE::Key::Up);  // From the first row.
  EXPECT_EQ(Panel::CodeForTests(), "BCD");
  key(TE::Key::Enter);
  EXPECT_EQ(Panel::CodeForTests(), "");

  open();
  key(TE::Key::Up);
  key(TE::Key::Down);  // Off Back again: Enter sends the code, too short here.
  key(TE::Key::Enter);
  EXPECT_EQ(Panel::CodeForTests(), "BCD");

  open();
  Dialog::Sample(Source::Adapter, 0, Pad());
  Dialog::Sample(Source::Adapter, 0, Pad(PAD_BUTTON_B));
  Dialog::Sample(Source::Adapter, 0, Pad());
  draw();
  EXPECT_EQ(Panel::CodeForTests(), "");

  open();
  x = 300, y = 120;
  draw();
  EXPECT_EQ(Panel::CodeForTests(), "BCD");
  draw(true);
  EXPECT_EQ(Panel::CodeForTests(), "");
  draw(false);
}

// The confirming A on the join panel never lands in the game: the page closes on it (as Live closes
// it on the answer) and the game sees that controller's A only once it was let go.
TEST(OrcaUXDialogInput, TheJoinPanelsConfirmingANeverReachesTheGame)
{
  namespace Panel = Omc::JoinPanel;
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::GetIO().DisplaySize = {0, 0};  // Drain the panel's input without drawing.
  ImGui::GetIO().IniFilename = nullptr;
  Dialog::ResetForTest();
  const Common::ScopeGuard cleanup([&] {
    Panel::Close();
    Panel::Draw();
    ImGui::DestroyContext(context);
    Dialog::ResetForTest();
  });
  Panel::Ask({}, "Keep playing", true);
  EXPECT_EQ(Dialog::Filter(Source::Adapter, 0, Pad()).button, 0);
  EXPECT_EQ(Dialog::Filter(Source::Adapter, 0, Pad(PAD_BUTTON_A)).button, 0);
  Panel::Draw(true);
  EXPECT_EQ(Panel::Take().choice, Panel::Choice::Offline);
  Panel::Close();
  for (int frame = 0; frame < 3; ++frame)
    EXPECT_EQ(Dialog::Filter(Source::Adapter, 0, Pad(PAD_BUTTON_A)).button, 0);
  EXPECT_EQ(Dialog::Filter(Source::Adapter, 0, Pad()).button, 0);
  LetGo();
  EXPECT_EQ(Dialog::Filter(Source::Adapter, 0, Pad(PAD_BUTTON_A)).button, PAD_BUTTON_A);
}

// Brawl Online's opt-in answers the same: the D-pad moves, A presses, B is "Not now", and the
// pointer moving onto a button focuses it, a click pressing it.
TEST(OrcaUXDialogInput, TheBrawlOnlineOptInAnswersTheControllerAndTheMouse)
{
  namespace OptIn = Orca::UX::BrawlOnlineOptIn;
  Orca::UX::BrawlOnlineSignIn::SetOnlineCheckForTest([] { return false; });
  Overlay overlay;
  Dialog::ResetForTest();
  const Common::ScopeGuard cleanup([&] {
    Orca::UX::BrawlOnlineSignIn::SetOnlineCheckForTest(nullptr);
    TE::SetCapturing(false);
    Dialog::ResetForTest();
  });
  std::optional<OptIn::Choice> chosen;
  const auto open = [&] {
    chosen.reset();
    ASSERT_TRUE(OptIn::Open(false, [&](OptIn::Choice choice) { chosen = choice; }));
  };
  float x = -1, y = -1;
  const auto draw = [&](bool down = false) {
    overlay.Frame(x, y, down, [] { OptIn::Draw(); });
  };
  const auto press = [&](u16 button) {
    Dialog::Sample(Source::Standard, 0, Pad(button));
    Dialog::Sample(Source::Standard, 0, Pad());
    draw();
  };

  open();
  Dialog::Sample(Source::Standard, 0, Pad());
  press(PAD_BUTTON_DOWN);
  EXPECT_FALSE(chosen.has_value());
  press(PAD_BUTTON_A);
  EXPECT_EQ(chosen, OptIn::Choice::NotNow);
  EXPECT_FALSE(TE::Capturing());
  open();
  press(PAD_BUTTON_B);
  EXPECT_EQ(chosen, OptIn::Choice::NotNow);
  open();
  press(PAD_BUTTON_A);
  EXPECT_EQ(chosen, OptIn::Choice::TurnOn);

  // The pointer down the middle ends on the second button, which Enter then presses.
  open();
  x = 640;
  for (y = 0; y < 720; y += 2)
    draw();
  EXPECT_FALSE(chosen.has_value());
  TE::Press(TE::Key::Enter, false);
  draw();
  EXPECT_EQ(chosen, OptIn::Choice::NotNow);

  // A click on the first button it reaches presses that one.
  open();
  for (y = 0; y < 720 && !chosen; y += 2)
  {
    draw();
    draw(true);
    draw(false);
  }
  EXPECT_EQ(chosen, OptIn::Choice::TurnOn);
}
