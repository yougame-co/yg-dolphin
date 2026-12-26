#pragma once
#include "loop.hpp"
#include "platform.hpp"

std::unique_ptr<ygonline::Platform> makePlatform(
    ygonline::Loop& loop, std::function<void(const std::string&)> log);
