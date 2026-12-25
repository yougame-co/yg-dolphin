#pragma once
#include <string>
constexpr int D_USER_IDX = 0;
constexpr int D_SESSION_WIIROOT_IDX = 1;
namespace File
{
inline std::string user_path = "./";
inline std::string sys_path, session_root;
inline std::string GetSysDirectory() { return sys_path; }
inline std::string GetUserPath(int idx) { return idx == D_SESSION_WIIROOT_IDX ? session_root : user_path; }
inline void CreateFullPath(const std::string&) {}
}
