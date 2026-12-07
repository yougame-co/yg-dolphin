// Writing JSON, next to the link engine's small reader (desktop/native/link/src/json.hpp).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

#include "json.hpp"

namespace ygonline {
namespace json = yglink::json;

inline std::string dump(const json::Value& v) {
  using T = json::Value::Type;
  switch (v.type) {
    case T::Null: return "null";
    case T::Bool: return v.boolean ? "true" : "false";
    case T::String: return json::quote(v.string);
    case T::Number: {
      char out[40];
      if (!std::isfinite(v.number)) return "null";
      if (std::floor(v.number) == v.number && std::fabs(v.number) < 9007199254740992.0)
        std::snprintf(out, sizeof out, "%lld", static_cast<long long>(v.number));
      else
        std::snprintf(out, sizeof out, "%.17g", v.number);
      return out;
    }
    case T::Array: {
      std::string out = "[";
      for (const auto& item : v.array) out += (out.size() > 1 ? "," : "") + dump(item);
      return out + "]";
    }
    case T::Object: {
      std::string out = "{";
      for (const auto& [key, item] : v.object) out += (out.size() > 1 ? "," : "") + json::quote(key) + ":" + dump(item);
      return out + "}";
    }
  }
  return "null";
}

// {"a":1,"b":"two"}: Object().num("a", 1).str("b", "two").text()
class Object {
public:
  Object& raw(std::string_view key, std::string_view value) {
    out_ += (out_.size() > 1 ? "," : "") + json::quote(key) + ":";
    out_ += value;
    return *this;
  }
  Object& str(std::string_view key, std::string_view value) { return raw(key, json::quote(value)); }
  Object& num(std::string_view key, int64_t value) { return raw(key, std::to_string(value)); }
  Object& flag(std::string_view key, bool value) { return raw(key, value ? "true" : "false"); }
  std::string text() const { return out_ + "}"; }

private:
  std::string out_ = "{";
};
}  // namespace ygonline
