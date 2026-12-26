// Capture Brawl Online's normal game log in the offline driver fixture.
// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include <string>

inline std::string netplay_log;
#define NOTICE_LOG_FMT(category, format, message, ...) netplay_log += #category " " + std::string(message) + "\n"
