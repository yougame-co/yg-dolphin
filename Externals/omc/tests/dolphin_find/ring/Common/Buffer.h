#pragma once
#include <cstdint>
#include <vector>
using u8 = uint8_t;
namespace Common
{
template <class T>
using UniqueBuffer = std::vector<T>;
}
