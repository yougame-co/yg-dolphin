#pragma once
#include <span>
#include "Common/Buffer.h"
#include "Core/System.h"

namespace OmcKit { struct Options; }
namespace State
{
bool InstallOmc(const OmcKit::Options&);
bool IsOmcResimulating();

// Private in Dolphin's State.cpp, exposed here to compile the example separately.
std::size_t SaveToBuffer(Core::System&, Common::UniqueBuffer<u8>&);
bool CheckIfStateLoadIsAllowed(Core::System&);
bool LoadFromBuffer(Core::System&, std::span<u8>, bool from_hle);
}
