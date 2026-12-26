#pragma once
namespace BrawlOnline
{
struct Engine
{
  void SetRollbackResimulating(bool);
  void ResetThrottleToNow();
};
Engine& GetEngine();
}
