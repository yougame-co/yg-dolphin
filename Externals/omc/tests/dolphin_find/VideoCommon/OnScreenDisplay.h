#pragma once
#include <string>
namespace OSD
{
enum class Duration { NORMAL, VERY_LONG };
enum class Color { YELLOW, RED };
inline std::string last;
inline void AddMessage(const std::string& text, Duration, Color) { last = text; }
}
