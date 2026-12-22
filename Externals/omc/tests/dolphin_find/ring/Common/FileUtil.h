#pragma once
#include <string>
constexpr int D_USER_IDX = 0;
namespace File
{
inline std::string GetUserPath(int) { return "./"; }
inline void CreateFullPath(const std::string&) {}
}
