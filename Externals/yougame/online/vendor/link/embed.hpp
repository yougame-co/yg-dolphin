// In-process control path. stop waits for callbacks; no line callback runs after it returns.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace yglink::embed {
struct Engine;
// On success the engine owns these handles, even if no attach command follows.
std::shared_ptr<Engine> start(std::function<void(std::string)> line,
                              uint64_t section = 0, uint64_t toApp = 0, uint64_t toGame = 0);
void command(Engine& engine, const std::string& json) noexcept;
void stop(Engine& engine) noexcept;
}  // namespace yglink::embed
