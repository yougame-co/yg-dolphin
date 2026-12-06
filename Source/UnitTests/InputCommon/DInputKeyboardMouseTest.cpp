// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <gtest/gtest.h>

#include "InputCommon/ControllerInterface/DInput/DInputKeyboardMouse.h"

using ciface::DInput::DInputKeyToVirtualKey;
using ciface::DInput::KeyboardMouse;

// Keys whose virtual key is the same in every layout, including the default pad mapping's.
TEST(OrcaDInputKeyboard, LayoutIndependentKeysMapToTheirVirtualKeys)
{
  const HKL layout = GetKeyboardLayout(0);
  struct Case
  {
    BYTE dik;
    UINT vk;
  };
  static constexpr Case cases[] = {
      {DIK_ESCAPE, VK_ESCAPE},     {DIK_RETURN, VK_RETURN},     {DIK_NUMPADENTER, VK_RETURN},
      {DIK_SPACE, VK_SPACE},       {DIK_TAB, VK_TAB},           {DIK_BACK, VK_BACK},
      {DIK_UP, VK_UP},             {DIK_DOWN, VK_DOWN},         {DIK_LEFT, VK_LEFT},
      {DIK_RIGHT, VK_RIGHT},       {DIK_HOME, VK_HOME},         {DIK_END, VK_END},
      {DIK_PRIOR, VK_PRIOR},       {DIK_NEXT, VK_NEXT},         {DIK_INSERT, VK_INSERT},
      {DIK_DELETE, VK_DELETE},     {DIK_LSHIFT, VK_LSHIFT},     {DIK_RSHIFT, VK_RSHIFT},
      {DIK_LCONTROL, VK_LCONTROL}, {DIK_RCONTROL, VK_RCONTROL}, {DIK_LMENU, VK_LMENU},
      {DIK_RMENU, VK_RMENU},       {DIK_LWIN, VK_LWIN},         {DIK_F1, VK_F1},
      {DIK_F12, VK_F12},           {DIK_PAUSE, VK_PAUSE},       {DIK_NUMLOCK, VK_NUMLOCK},
      {DIK_NUMPAD0, VK_NUMPAD0},   {DIK_NUMPAD7, VK_NUMPAD7},   {DIK_DECIMAL, VK_DECIMAL},
      {DIK_DIVIDE, VK_DIVIDE},     {DIK_MULTIPLY, VK_MULTIPLY}, {DIK_SUBTRACT, VK_SUBTRACT},
      {DIK_ADD, VK_ADD},
  };
  for (const Case& c : cases)
    EXPECT_EQ(DInputKeyToVirtualKey(c.dik, layout), c.vk) << "DIK 0x" << std::hex << int(c.dik);
}

// A device with neither DirectInput device, as on a PC that refuses background access, keeps the
// names mappings use: every key, the mouse buttons and the cursor.
TEST(OrcaDInputKeyboard, Win32DeviceKeepsTheMappingNames)
{
  KeyboardMouse device(nullptr, nullptr);
  for (const char* name : {"A", "X", "Z", "RETURN", "LSHIFT", "RCONTROL", "UP", "Shift", "Ctrl",
                           "Alt", "Click 0", "Click 4", "Cursor X+", "Cursor Y-"})
  {
    EXPECT_NE(device.FindInput(name), nullptr) << name;
  }
  // No movement axes without DirectInput.
  EXPECT_EQ(device.FindInput("Axis X+"), nullptr);
}

// With no window of its own in front, the Win32 device reads nothing.
TEST(OrcaDInputKeyboard, Win32DeviceReadsNothingWithoutItsWindowInFront)
{
  ciface::DInput::SetKeyboardMouseWindow(nullptr);
  KeyboardMouse device(nullptr, nullptr);
  EXPECT_EQ(device.UpdateInput(), ciface::Core::DeviceRemoval::Keep);
  for (const char* name : {"A", "RETURN", "LSHIFT", "Click 0"})
    EXPECT_EQ(device.FindInput(name)->GetState(), 0.0) << name;
}
