// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/BrawlOnline/BoUi.h"

#include <atomic>
#include <utility>

#include <imgui.h>

#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/UI/Hooks.h"
#include "BrawlOnline/UI/InputDisplayUI.h"
#include "BrawlOnline/UI/OnlineChatUI.h"
#include "BrawlOnline/UI/ReplayOverlayUI.h"
#include "BrawlOnline/UI/Style.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/MathUtil.h"
#include "Core/Config/MainSettings.h"
#include "Core/Orca/BrawlOnline/BoMode.h"
#include "Core/Orca/Profile.h"
#include "Core/Orca/UX/BrawlOnlineOptIn.h"
#include "Core/Orca/UX/BrawlOnlineSignIn.h"
#include "Core/Orca/UX/Kit.h"
#include "Core/Orca/UX/PartnerPanels.h"
#include "Core/Orca/UX/TextEntry.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/Present.h"

namespace Orca::BoMode
{
namespace
{
namespace TextEntry = Orca::UX::TextEntry;

// The chat box took TextEntry's capture (video thread; read from any).
std::atomic<bool> s_chat_holds{false};

// An editing key the chat box acts on itself, as ImGui's.
ImGuiKey ChatKey(TextEntry::Key key)
{
  switch (key)
  {
  case TextEntry::Key::Enter:
    return ImGuiKey_Enter;
  case TextEntry::Key::Escape:
    return ImGuiKey_Escape;
  case TextEntry::Key::Tab:
    return ImGuiKey_Tab;
  case TextEntry::Key::Up:
    return ImGuiKey_UpArrow;
  case TextEntry::Key::Down:
    return ImGuiKey_DownArrow;
  default:
    return ImGuiKey_None;
  }
}
}  // namespace

void InstallUiHooks()
{
  // Register before the mode check so an offline sign-in preview can draw in the shell too.
  UX::PartnerPanels::Get().Register(UX::BrawlOnlineOptIn::Draw);
  UX::PartnerPanels::Get().Register(UX::BrawlOnlineSignIn::Draw);
  if (!Enabled())
    return;
  // UX::Init already draws these panels. Only the legacy shell needs a separate overlay.
  if (!ShellActive())
    OSD::SetHostOverlay([] { UX::PartnerPanels::Get().Draw(); }, &UX::Kit::ReleaseGpu);
  ::BrawlOnline::UI::Hooks hooks;
  hooks.game_rect = [] {
    if (!g_presenter)
      return ::BrawlOnline::UI::Rect{};
    const MathUtil::Rectangle<int>& r = g_presenter->GetTargetRectangle();
    return ::BrawlOnline::UI::Rect{r.left, r.top, r.right, r.bottom};
  };
  hooks.show_messages = [] { return Config::Get(Config::MAIN_OSD_MESSAGES); };
  hooks.block_keyboard_mouse = ChatBlocksKeyboardMouse;
  // No make_icon: Orca draws no achievement badges, so messages go without icons.
  ::BrawlOnline::UI::SetHooks(std::move(hooks));
  // The clipboard lives in the ImGui context: none, nothing to install it in.
  if (ImGui::GetCurrentContext())
    ::VideoCommon::OnlineChatUI::InstallClipboard();
}

void ShutdownUi()
{
  // The box is gone with the OSD: a capture it held would leave every pad neutral.
  ChatBlocksKeyboardMouse(false);
}

void ChatBlocksKeyboardMouse(bool blocked)
{
  if (blocked == s_chat_holds.load())
    return;
  if (blocked)
  {
    // Another screen has the keyboard: it keeps it, and the box gets nothing typed.
    if (TextEntry::Capturing())
      return;
    TextEntry::SetCapturing(true);
    s_chat_holds.store(true);
    return;
  }
  s_chat_holds.store(false);
  TextEntry::SetCapturing(false);
}

bool ChatHoldsKeyboard()
{
  return s_chat_holds.load();
}

void FeedChatKeyboard()
{
  if (!s_chat_holds.load() || !ImGui::GetCurrentContext())
    return;
  ImGuiIO& io = ImGui::GetIO();
  for (const TextEntry::Event& event : TextEntry::Drain())
  {
    const ImGuiKey key = ChatKey(event.key);
    if (key == ImGuiKey_None)
    {
      TextEntry::FeedImGui(event);
      continue;
    }
    // A press: down and up together, as FeedImGui's.
    if (event.shift)
      io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
    if (event.shift)
      io.AddKeyEvent(ImGuiMod_Shift, false);
  }
}

std::string UiResourcesDir()
{
  constexpr char path[] = DIR_SEP "BrawlOnline" DIR_SEP "Resources" DIR_SEP;
#ifdef __APPLE__
  const std::string bundle = File::GetBundleDirectory();
  const std::string resources = bundle + "/Contents/Resources" + path;
  if (File::IsDirectory(resources))
    return resources;

  // For a standalone executable, Core Foundation returns its directory. GetExeDirectory goes
  // one level higher on macOS.
  if (File::IsDirectory(bundle + path))
    return bundle + path;
#endif
  return File::GetExeDirectory() + path;
}

bool AddUiFonts(ImFontAtlas* atlas, const std::string& user_osd_font)
{
  if (!Enabled())
    return false;
  const ::BrawlOnline::UI::Fonts fonts =
      ::BrawlOnline::UI::AddFonts(atlas, user_osd_font, UiResourcesDir(), true);
  ::VideoCommon::OnlineChatUI::SetFont(fonts.chat);
  ::VideoCommon::ReplayOverlayUI::SetFont(fonts.chat);
  return true;
}

bool SetUiStyle(ImGuiStyle& style, float scale)
{
  if (!Enabled())
    return false;
  ::BrawlOnline::UI::SetStyle(style, scale);
  return true;
}

void DrawUi(float scale)
{
  if (!Enabled())
    return;
  FeedChatKeyboard();
  ::BrawlOnline::UI::InputDisplay::Display(scale);
  // Orca's FPS box reports no edge: the folded chat bar takes the corner, the messages under it.
  ::VideoCommon::OnlineChatUI::SetTopLeftBoxRight(0.0f);
  ::VideoCommon::OnlineChatUI::Display(scale);
  ::VideoCommon::ReplayOverlayUI::Display(scale);
}

float MessagesTop()
{
  return Enabled() ? ::VideoCommon::OnlineChatUI::CornerBarBottom() : 0.0f;
}

bool GameDrawsForWindow()
{
  return Enabled() && ::Online::GameBridge::DrawsForWindow();
}

bool GameDrawsForScreen()
{
  return Enabled() && ::Online::GameBridge::DrawsForScreen();
}

bool GameDrawsStandard()
{
  return Enabled() && ::Online::GameBridge::DrawsStandard();
}

bool HandleCommand(std::string_view command)
{
  if (!Enabled() || command != "bo-chat")
    return false;
  ::VideoCommon::OnlineChatUI::Activate();
  return true;
}

std::optional<std::string> ChatKeyOverride()
{
  if (!Enabled())
    return std::nullopt;
  std::string key = Config::Get(Config::ONLINE_CHAT_KEY);
  if (key.empty())
    return std::nullopt;
  return key;
}

void SetChatKeyLabel(std::string_view expression)
{
  if (Enabled())
    ::VideoCommon::OnlineChatUI::SetChatKey(expression);
}
}  // namespace Orca::BoMode
