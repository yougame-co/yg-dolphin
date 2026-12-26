// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// ORCA_BRAWL_ONLINE builds only: BO mode's in-game UI hooks (Core/Orca/BrawlOnline/BoUi.h), without
// a renderer.

#include <array>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/UI/Hooks.h"
#include "BrawlOnline/UI/OnlineChatUI.h"
#include "BrawlOnline/UI/ReplayOverlayUI.h"
#include "Common/CommonTypes.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/ScopeGuard.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/BrawlOnline/BoUi.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/BrawlOnlineOptIn.h"
#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/Orca/UX/TextEntry.h"
#include "UICommon/UICommon.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace
{
namespace TE = Orca::UX::TextEntry;

void SetEnv(const char* name, const std::string& value)
{
#ifdef _WIN32
  _putenv_s(name, value.c_str());
#else
  if (value.empty())
    unsetenv(name);
  else
    setenv(name, value.c_str(), 1);
#endif
}

class OrcaBrawlOnlineUi : public testing::Test
{
protected:
  static void SetUpTestSuite()
  {
    s_user_dir = File::CreateTempDir();
    UICommon::SetUserDirectory(s_user_dir);
    Config::Init();
    SConfig::Init();
  }

  static void TearDownTestSuite()
  {
    SConfig::Shutdown();
    Config::Shutdown();
    File::DeleteDirRecursively(s_user_dir);
  }

  void SetUp() override
  {
    BrawlOnline::UI::SetHooks({});
    TE::SetCapturing(false);
    Orca::BoMode::SetEnabledForTests(true);
    Orca::BoMode::ChatBlocksKeyboardMouse(false);
  }

  void TearDown() override
  {
    Orca::BoMode::ChatBlocksKeyboardMouse(false);
    TE::SetCapturing(false);
    BrawlOnline::UI::SetHooks({});
    Config::SetCurrent(Config::ONLINE_CHAT_KEY, Config::ONLINE_CHAT_KEY.GetDefaultValue());
    Config::SetCurrent(Config::MAIN_OSD_MESSAGES, Config::MAIN_OSD_MESSAGES.GetDefaultValue());
    Orca::BoMode::SetEnabledForTests(std::nullopt);
  }

  // What ImGui has queued since the context was made: typed characters, and key presses.
  static std::u32string QueuedText()
  {
    std::u32string text;
    for (const ImGuiInputEvent& e : GImGui->InputEventsQueue)
    {
      if (e.Type == ImGuiInputEventType_Text)
        text += static_cast<char32_t>(e.Text.Char);
    }
    return text;
  }
  static std::vector<ImGuiKey> QueuedPresses()
  {
    std::vector<ImGuiKey> keys;
    for (const ImGuiInputEvent& e : GImGui->InputEventsQueue)
    {
      if (e.Type == ImGuiInputEventType_Key && e.Key.Down)
        keys.push_back(e.Key.Key);
    }
    return keys;
  }

  static inline std::string s_user_dir;
};
}  // namespace

// BO mode off: no core UI hook is set, nothing takes the keyboard or draws, and Orca's own fonts,
// style, presenter shapes and hotkeys stay.
TEST_F(OrcaBrawlOnlineUi, OffNoHookFires)
{
  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::InstallUiHooks();
  const BrawlOnline::UI::Hooks& hooks = BrawlOnline::UI::GetHooks();
  EXPECT_FALSE(hooks.game_rect);
  EXPECT_FALSE(hooks.show_messages);
  EXPECT_FALSE(hooks.block_keyboard_mouse);
  EXPECT_FALSE(hooks.make_icon);

  EXPECT_FALSE(Orca::BoMode::AddUiFonts(nullptr, ""));
  EXPECT_FALSE(Orca::BoMode::HandleCommand("bo-chat"));
  ImGuiStyle style;
  EXPECT_FALSE(Orca::BoMode::SetUiStyle(style, 2.0f));
  // No ImGui context here: drawing would need one, so this only passes if nothing is drawn.
  Orca::BoMode::DrawUi(1.0f);
  Orca::BoMode::FeedChatKeyboard();
  EXPECT_EQ(Orca::BoMode::MessagesTop(), 0.0f);
  EXPECT_FALSE(Orca::BoMode::GameDrawsForWindow());
  EXPECT_FALSE(Orca::BoMode::GameDrawsForScreen());
  EXPECT_FALSE(Orca::BoMode::GameDrawsStandard());
  Config::SetCurrent(Config::ONLINE_CHAT_KEY, std::string("`Y`"));
  EXPECT_FALSE(Orca::BoMode::ChatKeyOverride());
  EXPECT_FALSE(TE::Capturing());
}

// On: the hooks are Orca's. Messages follow Orca's OSD setting; no presenter, no rectangle (the
// core then uses the whole window); no icons.
TEST_F(OrcaBrawlOnlineUi, OnHooksAreOrcas)
{
  Orca::BoMode::InstallUiHooks();
  const BrawlOnline::UI::Hooks& hooks = BrawlOnline::UI::GetHooks();
  ASSERT_TRUE(hooks.game_rect);
  ASSERT_TRUE(hooks.show_messages);
  ASSERT_TRUE(hooks.block_keyboard_mouse);
  EXPECT_FALSE(hooks.make_icon);

  Config::SetCurrent(Config::MAIN_OSD_MESSAGES, false);
  EXPECT_FALSE(hooks.show_messages());
  Config::SetCurrent(Config::MAIN_OSD_MESSAGES, true);
  EXPECT_TRUE(hooks.show_messages());

  const BrawlOnline::UI::Rect rect = hooks.game_rect();
  EXPECT_EQ(rect.right - rect.left, 0);
  EXPECT_EQ(rect.bottom - rect.top, 0);

  // Nothing draws for the window's or the screen's shape until the game bridge says so.
  EXPECT_FALSE(Orca::BoMode::GameDrawsForWindow());
  EXPECT_FALSE(Orca::BoMode::GameDrawsForScreen());
  EXPECT_FALSE(Orca::BoMode::GameDrawsStandard());
}

// With an ImGui context (OnScreenUI's), the text boxes get the core's clipboard; off, ImGui's own.
TEST_F(OrcaBrawlOnlineUi, ClipboardOnlyWhenOn)
{
  ImGuiContext* context = ImGui::CreateContext();
  const auto own_get = ImGui::GetPlatformIO().Platform_GetClipboardTextFn;
  Orca::BoMode::SetEnabledForTests(false);
  Orca::BoMode::InstallUiHooks();
  EXPECT_EQ(ImGui::GetPlatformIO().Platform_GetClipboardTextFn, own_get);
  Orca::BoMode::SetEnabledForTests(true);
  Orca::BoMode::InstallUiHooks();
  EXPECT_NE(ImGui::GetPlatformIO().Platform_GetClipboardTextFn, own_get);
  ImGui::DestroyContext(context);
}

TEST_F(OrcaBrawlOnlineUi, OfflineSignInUsesAppTextWithoutASession)
{
  namespace SignIn = Orca::UX::BrawlOnlineSignIn;
  const auto old_switch = Orca::GetEnv("ORCA_TEST_BO_SIGNIN_PANEL");
  const auto old_label = Orca::GetEnv("YOUGAME_TEST_LABEL");
  const auto old_session = Orca::GetEnv("ORCA_SESSION");
  const auto old_shell = Orca::GetEnv("ORCA_BO_SHELL");
  const Common::ScopeGuard restore([&] {
    SetEnv("ORCA_BO_SHELL", old_shell);
    SignIn::Close();
    TE::ForgetKeyboardForTest();
    OSD::SetHostOverlay({});
    SetEnv("ORCA_TEST_BO_SIGNIN_PANEL", old_switch);
    SetEnv("YOUGAME_TEST_LABEL", old_label);
    SetEnv("ORCA_SESSION", old_session);
  });
  SetEnv("ORCA_SESSION", "");
  // Without a session or the shell: the panel's own host overlay (with the shell, UX draws it).
  SetEnv("ORCA_BO_SHELL", "0");
  SetEnv("ORCA_TEST_BO_SIGNIN_PANEL", "1");
  SetEnv("YOUGAME_TEST_LABEL", "");
  EXPECT_FALSE(SignIn::OpenTestPanelIfRequested());
  EXPECT_FALSE(SignIn::IsOpen());
  SetEnv("YOUGAME_TEST_LABEL", "offline-panel");
#ifdef ORCA_BO_LIVE
  EXPECT_FALSE(SignIn::OpenTestPanelIfRequested());
  EXPECT_FALSE(SignIn::IsOpen());
  EXPECT_FALSE(TE::Capturing());
#else
  ASSERT_TRUE(SignIn::TestPanelEnabled());
  Orca::BoMode::YouGameIdentity();
  ASSERT_TRUE(SignIn::IsOpen());
  ASSERT_TRUE(TE::PadCaptured());
  ImGuiContext* context = ImGui::CreateContext();
  const Common::ScopeGuard destroy([&] { ImGui::DestroyContext(context); });
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
  io.Fonts->AddFontDefault();
  io.DisplaySize = ImVec2(1280, 720);
  Orca::BoMode::InstallUiHooks();
  const auto draw = [](int frames) {
    while (frames-- > 0)
    {
      ImGui::NewFrame();
      OSD::DrawHostOverlay();
      ImGui::Render();
    }
  };
  draw(3);
  const ImGuiInputTextState& edit = context->InputTextState;
  const ImGuiID email = context->ActiveId;
  ASSERT_NE(email, 0u);
  // One stdin read, including submit. The test form stays open and keeps both fields.
  TE::AppLine("text 6162");
  TE::AppLine("key tab");
  TE::AppLine("text 6364");
  TE::AppLine("key enter");
  draw(10);
  ASSERT_TRUE(SignIn::IsOpen());
  EXPECT_NE(context->ActiveId, email);
  EXPECT_TRUE(edit.Flags & ImGuiInputTextFlags_Password);
  EXPECT_TRUE(edit.TextA.Data && std::string_view(edit.TextA.Data) == "cd");
  TE::PressFromPad(TE::Key::Up);
  draw(3);
  EXPECT_EQ(context->ActiveId, email);
  EXPECT_FALSE(edit.Flags & ImGuiInputTextFlags_Password);
  EXPECT_TRUE(edit.TextA.Data && std::string_view(edit.TextA.Data) == "ab");
  TE::PressFromPad(TE::Key::Escape);
  draw(1);
  EXPECT_FALSE(SignIn::IsOpen());
  EXPECT_FALSE(TE::Capturing());
  EXPECT_EQ(edit.ID, 0u);

  namespace OptIn = Orca::UX::BrawlOnlineOptIn;
  ASSERT_TRUE(OptIn::Open(false, {}));
  draw(2);
  EXPECT_GT(ImGui::GetDrawData()->TotalVtxCount, 0);
  EXPECT_TRUE(TE::OverForm(640, 360));
  TE::PressFromPad(TE::Key::Escape);
  draw(1);
  EXPECT_FALSE(OptIn::IsOpen());
  EXPECT_FALSE(TE::Capturing());
#endif
}

// The chat box taking the keyboard is TextEntry's capture, and only while it has it.
TEST_F(OrcaBrawlOnlineUi, ChatTypingIsTextEntryCapture)
{
  Orca::BoMode::InstallUiHooks();
  const auto& block = BrawlOnline::UI::GetHooks().block_keyboard_mouse;
  ASSERT_TRUE(block);
  EXPECT_FALSE(TE::Capturing());

  block(true);
  EXPECT_TRUE(TE::Capturing());
  EXPECT_TRUE(Orca::BoMode::ChatHoldsKeyboard());
  // Every frame drawn says it again: still one capture.
  block(true);
  EXPECT_TRUE(TE::Capturing());

  block(false);
  EXPECT_FALSE(TE::Capturing());
  EXPECT_FALSE(Orca::BoMode::ChatHoldsKeyboard());
  block(false);
  EXPECT_FALSE(TE::Capturing());
}

// Another screen's capture (the Brawl Online sign-in) is not the box's: the box neither takes it
// nor ends it, and gets nothing typed into that screen.
TEST_F(OrcaBrawlOnlineUi, ChatLeavesAnotherScreensCaptureAlone)
{
  Orca::BoMode::InstallUiHooks();
  const auto& block = BrawlOnline::UI::GetHooks().block_keyboard_mouse;
  TE::SetCapturing(true);
  block(true);
  EXPECT_FALSE(Orca::BoMode::ChatHoldsKeyboard());
  block(false);
  EXPECT_TRUE(TE::Capturing());

  ImGuiContext* context = ImGui::CreateContext();
  block(true);
  TE::Type("pw");
  Orca::BoMode::FeedChatKeyboard();
  EXPECT_TRUE(QueuedText().empty());
  // Still there for the screen that holds the keyboard.
  EXPECT_EQ(TE::Drain().size(), 2u);
  ImGui::DestroyContext(context);
}

// While the box holds the keyboard, what is typed reaches ImGui: text as characters, editing keys
// as FeedImGui passes them, and the keys the box acts on (Enter, Escape, Tab, Up, Down) as presses.
TEST_F(OrcaBrawlOnlineUi, TypingReachesTheChatBox)
{
  ImGuiContext* context = ImGui::CreateContext();
  Orca::BoMode::ChatBlocksKeyboardMouse(true);
  ASSERT_TRUE(Orca::BoMode::ChatHoldsKeyboard());
  TE::Type("gg");
  TE::Press(TE::Key::Backspace, false);
  TE::Press(TE::Key::Enter, false);
  TE::Press(TE::Key::Escape, false);
  TE::Press(TE::Key::Up, false);
  Orca::BoMode::FeedChatKeyboard();
  EXPECT_EQ(QueuedText(), U"gg");
  const std::vector<ImGuiKey> presses = QueuedPresses();
  const std::vector<ImGuiKey> expected = {ImGuiKey_Backspace, ImGuiKey_Enter, ImGuiKey_Escape,
                                          ImGuiKey_UpArrow};
  EXPECT_EQ(presses, expected);
  EXPECT_TRUE(TE::Drain().empty());

  // Let go: what is typed then queues nowhere.
  Orca::BoMode::ChatBlocksKeyboardMouse(false);
  TE::Type("x");
  Orca::BoMode::FeedChatKeyboard();
  EXPECT_EQ(QueuedText(), U"gg");
  ImGui::DestroyContext(context);
}

// The OSD going away lets go of the box's capture, or every pad would stay neutral.
TEST_F(OrcaBrawlOnlineUi, ShutdownLetsGo)
{
  Orca::BoMode::ChatBlocksKeyboardMouse(true);
  ASSERT_TRUE(TE::Capturing());
  Orca::BoMode::ShutdownUi();
  EXPECT_FALSE(TE::Capturing());
  EXPECT_FALSE(Orca::BoMode::ChatHoldsKeyboard());
}

// The launcher's chat key ([Online] ChatKey) replaces the hotkey's binding only when set.
TEST_F(OrcaBrawlOnlineUi, ChatKeyOverride)
{
  EXPECT_FALSE(Orca::BoMode::ChatKeyOverride());
  Config::SetCurrent(Config::ONLINE_CHAT_KEY, std::string("`Y`"));
  ASSERT_TRUE(Orca::BoMode::ChatKeyOverride());
  EXPECT_EQ(*Orca::BoMode::ChatKeyOverride(), "`Y`");
}

// The fonts the core's UI asks for (core/ui Style.cpp) sit next to the executable in this build,
// as Orca carries them (Data/BrawlOnline/Resources, plus Orca's own OSD font).
TEST_F(OrcaBrawlOnlineUi, TheCoresFontsAreThere)
{
  const std::string dir = Orca::BoMode::UiResourcesDir();
  struct Expected
  {
    const char* name;
    u64 size;
  };
  constexpr std::array<Expected, 3> pinned = {{{"NotoSans-Regular.ttf", 591132},
                                               {"NotoSansJP-Regular.ttf", 3004052},
                                               {"NotoSans_OFL.txt", 9214}}};
  for (const Expected& file : pinned)
  {
    EXPECT_TRUE(File::Exists(dir + file.name)) << file.name;
    EXPECT_EQ(File::GetSize(dir + file.name), file.size) << file.name;
  }
  EXPECT_TRUE(File::Exists(dir + "OSD_Font.ttf"));
}

// On, the atlas gets the core's two fonts (the OSD font, then Noto Sans with Noto Sans JP merged
// into it); off, nothing is added and Orca's own fonts follow.
TEST_F(OrcaBrawlOnlineUi, FontsLoadOnlyWhenOn)
{
  ImGuiContext* context = ImGui::CreateContext();
  ImFontAtlas* atlas = ImGui::GetIO().Fonts;
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_FALSE(Orca::BoMode::AddUiFonts(atlas, ""));
  EXPECT_EQ(atlas->Fonts.Size, 0);
  Orca::BoMode::SetEnabledForTests(true);
  EXPECT_TRUE(Orca::BoMode::AddUiFonts(atlas, ""));
  EXPECT_EQ(atlas->Fonts.Size, 2);
  // The chat and the overlay hold the chat font: let go of it with the context.
  ::VideoCommon::OnlineChatUI::SetFont(nullptr);
  ::VideoCommon::ReplayOverlayUI::SetFont(nullptr);
  ImGui::DestroyContext(context);
}

// `bo-chat` on stdin opens the chat box with BO mode on; any other command is not BO mode's.
TEST_F(OrcaBrawlOnlineUi, ChatOpensFromStdin)
{
  EXPECT_TRUE(Orca::BoMode::HandleCommand("bo-chat"));
  EXPECT_FALSE(Orca::BoMode::HandleCommand("chat"));
  EXPECT_FALSE(Orca::BoMode::HandleCommand(""));
  Orca::BoMode::SetEnabledForTests(false);
  EXPECT_FALSE(Orca::BoMode::HandleCommand("bo-chat"));
}
