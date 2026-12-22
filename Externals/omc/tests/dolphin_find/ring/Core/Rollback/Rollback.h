#pragma once
#include <cstddef>
#include "Core/System.h"
namespace Rollback
{
class SnapshotRing
{
public:
  explicit SnapshotRing(std::size_t slots);
  void Save(Core::System&, s64);
  bool Load(Core::System&, s64);
  bool Has(s64) const;
  void ExpandSlots(std::size_t);
  void Reset(Core::System&);
};
void BeginResimulationBatch(Core::System&);
void SetResimulating(bool);
bool IsResimulating();
}
