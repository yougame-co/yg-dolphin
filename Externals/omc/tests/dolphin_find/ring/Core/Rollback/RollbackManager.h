#pragma once
#include "Core/System.h"
namespace Rollback
{
constexpr int NUM_SAVE_SLOTS = 8;
class RollbackManager
{
public:
  static RollbackManager& Get();
  static constexpr s64 NO_TAG = -2;
  void EndRegionMode();
  void ToggleFrameSave();
  void SaveFrame(Core::System&, s64);
  int SlotsBackForTag(s64);
  bool LoadFrame(Core::System&, int);
};
}
