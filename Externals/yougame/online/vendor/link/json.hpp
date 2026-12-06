// A small strict JSON reader and writer for the helper's command lines (from the app only). Bounded
// depth and size; duplicate keys keep the first value (lookups stop at the first match).
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yglink::json {
struct Value {
  enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Value> array;
  std::vector<std::pair<std::string, Value>> object;

  const Value* get(std::string_view key) const;  // objects only; nullptr when absent
  std::optional<std::string> str(std::string_view key) const;
  std::optional<double> num(std::string_view key) const;
  std::optional<bool> flag(std::string_view key) const;
  // An integer field in [min, max].
  std::optional<int64_t> integer(std::string_view key, int64_t min, int64_t max) const;
};

// Parses one complete JSON text (at most 64 KiB, nesting at most 16). nullopt on any error.
std::optional<Value> parse(std::string_view text);
// For text from a site or a game, where one odd part must not lose the rest: at most 2 MiB, a list or object
// nested deeper than 16 reads as null, half of a surrogate pair reads as U+FFFD.
std::optional<Value> parseLoose(std::string_view text);
// A JSON string literal, quotes included.
std::string quote(std::string_view s);
}  // namespace yglink::json
