#pragma once
#include "Core/System.h"
namespace Orca::Net { struct Pads {}; }
namespace Rollback
{
class RingPort
{
public:
  RingPort(Core::System&, int);
  void Save(int);
  bool Load(int);
  void SetResimulating(bool);
  void SetPads(int, const Orca::Net::Pads&);
  void ResetPacing();
};
}
