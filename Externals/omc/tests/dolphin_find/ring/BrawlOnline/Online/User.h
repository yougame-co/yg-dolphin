// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once
#include <string>
namespace Online
{
struct User
{
  std::string display_name = "Example#123";
  bool IsLoggedIn() const { return !display_name.empty(); }
  User GetUserInfo() const { return *this; }
};
namespace Client
{
inline User& GetUser() { static User user; return user; }
}
}
