#pragma once
using u8 = unsigned char;
struct GCPadStatus
{
  static constexpr int MAIN_STICK_CENTER_X = 128, MAIN_STICK_RADIUS = 127;
  int button = 0, triggerLeft, triggerRight, stickX, stickY, substickX, substickY;
  int analogA, analogB;
  bool isConnected;
};
enum
{
  PAD_BUTTON_A, PAD_BUTTON_B, PAD_BUTTON_DOWN, PAD_BUTTON_LEFT, PAD_BUTTON_RIGHT,
  PAD_BUTTON_START, PAD_BUTTON_UP, PAD_BUTTON_X, PAD_BUTTON_Y, PAD_TRIGGER_L,
  PAD_TRIGGER_R, PAD_TRIGGER_Z
};
