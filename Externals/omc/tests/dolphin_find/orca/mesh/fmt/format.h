// Offline fixture. Orca's scheduler key formatter uses only C++20 format specifiers.
#pragma once
#include <format>
namespace fmt
{
using std::format;
using std::format_parse_context;
template <class T> struct formatter : std::formatter<T> {};
}
