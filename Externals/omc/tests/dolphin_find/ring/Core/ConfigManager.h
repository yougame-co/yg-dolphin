#pragma once
struct SConfig
{
  static SConfig& GetInstance() { static SConfig c; return c; }
  std::string game_id = "mock";
  std::string GetGameID() { return game_id; }
};
