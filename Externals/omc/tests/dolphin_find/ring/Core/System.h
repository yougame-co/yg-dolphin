#pragma once
#include <cstdint>
using s64 = int64_t;
namespace PowerPC
{
constexpr int LR = 0, CTR = 1;
struct PowerPCState
{
  uint32_t gpr[32]{}, pc = 0, npc = 0, spr[2]{};
  struct Pair
  {
    uint64_t PS0AsU64() const { return 0; }
    uint64_t PS1AsU64() const { return 0; }
    void SetBoth(uint64_t, uint64_t) {}
  } ps[32];
  struct { uint8_t fields[8]{}; } cr;
  struct { uint32_t Hex = 0; } fpscr;
  uint8_t xer_ca = 0, xer_so_ov = 0;
  uint16_t xer_stringctrl = 0;
  struct { template<class... A> void Invalidate(A&&...) {} } iCache;
};
inline void RoundingModeUpdated(PowerPCState&) {}
}
constexpr int SPR_LR = PowerPC::LR, SPR_CTR = PowerPC::CTR;
namespace CPU
{
enum class State { Running };
}
namespace Core
{
struct Machine
{
  uint32_t frame = 0, value = 0;
};
class System
{
public:
  static System& GetInstance() { static System s; return s; }
  Machine game;
  PowerPC::PowerPCState ppc;
  auto& GetPPCState() { return ppc; }
  auto& GetMemory() { return *this; }
  auto& GetCPU() { return *this; }
  auto& GetFifo() { return *this; }
  auto& GetCoreTiming() { return *this; }
  CPU::State GetState() { return CPU::State::Running; }
  int GetTicks() { return 0; }
  void ResetThrottleToNow() {}
  int GetRamSizeReal() { return 0; }
  int GetExRamSizeReal() { return 0; }
  void CopyFromEmu(void*, uint32_t, uint32_t) {}
  void CopyToEmu(uint32_t, const void*, uint32_t) {}
};
class CPUThreadGuard
{
public:
  explicit CPUThreadGuard(System&) {}
};
}
