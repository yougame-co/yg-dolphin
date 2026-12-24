#pragma once
#include <cstdint>
#include <cstring>
#include <vector>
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
  bool IsWii() const { return true; }
  Machine game;
  PowerPC::PowerPCState ppc;
  auto& GetPPCState() { return ppc; }
  auto& GetMemory() { return *this; }
  auto& GetCPU() { return *this; }
  auto& GetFifo() { return *this; }
#ifdef OMC_TEST_ROLLBACK_FIFO
  std::vector<bool> determinism;
  void SetRollbackSessionDeterminism(bool on) { determinism.push_back(on); }
#endif
  auto& GetCoreTiming() { return *this; }
  CPU::State GetState() { return CPU::State::Running; }
  int GetTicks() { return 0; }
  void ResetThrottleToNow() {}
  std::vector<uint8_t> ram, exram;
  int GetRamSizeReal() { return int(ram.size()); }
  int GetExRamSizeReal() { return int(exram.size()); }
  uint8_t* Address(uint32_t a)
  {
    return a >= 0x90000000 ? exram.data() + (a - 0x90000000) : ram.data() + (a - 0x80000000);
  }
  void CopyFromEmu(void* out, uint32_t a, uint32_t n) { std::memcpy(out, Address(a), n); }
  void CopyToEmu(uint32_t a, const void* in, uint32_t n) { std::memcpy(Address(a), in, n); }
};
class CPUThreadGuard
{
public:
  explicit CPUThreadGuard(System&) {}
};
}
