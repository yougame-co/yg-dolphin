// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

// BO mode's in-game UI (ORCA_BRAWL_ONLINE builds only): the Brawl Online core's on-screen messages,
// chat window, input display and replay overlay (core/ui), drawn in Orca's OSD the way the core's
// own Dolphin tree draws them. Every call here does nothing (or returns false, 0 or nothing) with
// BO mode off, so Orca's own OSD, fonts and style are as before.
//
// The chat box's keyboard is Orca's TextEntry: while the box has it, TextEntry captures (window
// loops and the desktop app hand their keys to it, every pad reads neutral, Orca's own keys see
// nothing), and the chat drains what was typed into ImGui. The box never takes or drops a capture
// another screen (the Brawl Online sign-in) holds.
//
// This header carries none of the core's headers: Orca's own files include it.

#pragma once

#include <optional>
#include <string>
#include <string_view>

struct ImFontAtlas;
struct ImGuiStyle;

namespace Orca::BoMode
{
// OnScreenUI::Initialize, under the ImGui lock, after the context is made: the core's UI hooks
// (the game's rectangle, whether messages show, the chat box's keyboard) and the clipboard for its
// text boxes (DolphinNoGUI gives none: ImGui's own; Win32's on Windows).
void InstallUiHooks();
// OnScreenUI's destructor: lets go of a capture the chat box holds. Any mode (nothing to let go of
// with BO mode off).
void ShutdownUi();
// The chat box has the keyboard (the core's block_keyboard_mouse hook, every frame it draws):
// TextEntry captures while it does, unless another screen already captures.
void ChatBlocksKeyboardMouse(bool blocked);
// Whether the chat box holds TextEntry's capture (it took it and has not let go).
bool ChatHoldsKeyboard();
// Video thread, with an ImGui context: what was typed while the chat box holds the capture, passed
// to ImGui (characters and editing keys as TextEntry::FeedImGui does; Enter, Escape, Tab, Up and
// Down as key presses, which the box acts on). Nothing while it does not hold it.
void FeedChatKeyboard();

// BrawlOnline/Resources in the macOS app's Resources directory or beside the executable,
// with a trailing separator.
std::string UiResourcesDir();
// OnScreenUI::Initialize's fonts: the core's (the player's OSD font, else the OSD font in
// UiResourcesDir, as the atlas's first, then Noto Sans with Noto Sans JP merged), given to the chat
// and the replay overlay. False with BO mode off: Orca's own then.
bool AddUiFonts(ImFontAtlas* atlas, const std::string& user_osd_font);
// OnScreenUI::SetScale: the core's style at `scale`. False with BO mode off: Orca's own then.
bool SetUiStyle(ImGuiStyle& style, float scale);

// OnScreenUI's frame, under the ImGui lock, after Orca's debug windows: the input display, the
// chat window and the replay overlay, with what was typed fed to the chat first.
void DrawUi(float scale);
// OnScreenUI::Finalize: where the on-screen messages may start, under the folded chat bar when it
// sits in the top-left corner. 0 with BO mode off.
float MessagesTop();

// Present: the plugin draws for the window's shape (stretch allowed) or the screen's (no widescreen
// hack). False with BO mode off.
bool GameDrawsForWindow();
bool GameDrawsForScreen();
// Present: the plugin draws Brawl's Options > Screen > Standard 4:3 picture as the player chose it
// (BO 0.2.63): Auto's box is then 4:3. False with BO mode off.
bool GameDrawsStandard();

// A command line on stdin (DolphinNoGUI's embed and test commands): `bo-chat` opens the chat box,
// as the core's chat hotkey does (DolphinNoGUI reads no hotkeys). True when it was BO mode's
// command and ran; false with BO mode off, or for any other command.
bool HandleCommand(std::string_view command);

// HotkeyManagerEmu::LoadConfig: the launcher's chat key ([Online] ChatKey), which replaces the chat
// hotkey's binding. nullopt with BO mode off or none set.
std::optional<std::string> ChatKeyOverride();
// The chat hotkey's binding, for the chat window's title ("Chat (T)"). Nothing with BO mode off.
void SetChatKeyLabel(std::string_view expression);
}  // namespace Orca::BoMode
