// Only used to label a log message.
#pragma once
#include <string>
namespace Common
{
template <class Bytes> std::string BytesToHexString(const Bytes&) { return {}; }
}
