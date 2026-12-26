#pragma once
#include "Core/System.h"
namespace HLE
{
enum class HookType { Start, Replace };
inline uint32_t GetHookByAddress(uint32_t) { return 0; }
inline const char* GetHookNameByIndex(uint32_t) { return ""; }
inline HookType GetHookTypeByIndex(uint32_t) { return HookType::Start; }
inline void Patch(Core::System&, uint32_t, const char*) {}
inline void Execute(const Core::CPUThreadGuard&, uint32_t, uint32_t) {}
}
