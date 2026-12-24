#pragma once
#include "loop.hpp"
#include "platform.hpp"

// Read beside the executable without creating a platform or loading networking libraries.
std::string readNativeConfig();
std::unique_ptr<ygonline::Platform> makePlatform(
    ygonline::Loop& loop, std::function<void(const std::string&)> log);
