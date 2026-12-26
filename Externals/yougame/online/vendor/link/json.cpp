#include "json.hpp"

#include <cmath>
#include <cstdlib>

namespace yglink::json {
namespace {
struct Parser {
  std::string_view s;
  size_t i = 0;
  bool loose = false;
  int depth = 0;

  void ws() {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
  }
  bool lit(std::string_view word) {
    if (s.substr(i, word.size()) != word) return false;
    i += word.size();
    return true;
  }
  static int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }
  bool u4(uint32_t* out) {
    if (i + 4 > s.size()) return false;
    uint32_t v = 0;
    for (int k = 0; k < 4; ++k) {
      const int h = hex(s[i + k]);
      if (h < 0) return false;
      v = v << 4 | uint32_t(h);
    }
    i += 4;
    *out = v;
    return true;
  }
  static void utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += char(cp);
    else if (cp < 0x800) { out += char(0xC0 | cp >> 6); out += char(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { out += char(0xE0 | cp >> 12); out += char(0x80 | (cp >> 6 & 63)); out += char(0x80 | (cp & 63)); }
    else { out += char(0xF0 | cp >> 18); out += char(0x80 | (cp >> 12 & 63)); out += char(0x80 | (cp >> 6 & 63)); out += char(0x80 | (cp & 63)); }
  }
  bool string(std::string* out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    while (i < s.size()) {
      const unsigned char c = static_cast<unsigned char>(s[i++]);
      if (c == '"') return true;
      if (c < 0x20) return false;
      if (c != '\\') { *out += char(c); continue; }
      if (i >= s.size()) return false;
      const char e = s[i++];
      switch (e) {
        case '"': *out += '"'; break;
        case '\\': *out += '\\'; break;
        case '/': *out += '/'; break;
        case 'b': *out += '\b'; break;
        case 'f': *out += '\f'; break;
        case 'n': *out += '\n'; break;
        case 'r': *out += '\r'; break;
        case 't': *out += '\t'; break;
        case 'u': {
          uint32_t cp;
          if (!u4(&cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00) {
            const size_t after = i;
            uint32_t low;
            if (lit("\\u") && u4(&low) && low >= 0xDC00 && low < 0xE000) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            } else {
              if (!loose) return false;
              i = after;
              cp = 0xFFFD;
            }
          } else if (cp >= 0xDC00 && cp < 0xE000) {
            if (!loose) return false;
            cp = 0xFFFD;
          }
          utf8(*out, cp);
          break;
        }
        default: return false;
      }
    }
    return false;
  }
  bool number(double* out) {
    const size_t start = i;
    if (i < s.size() && s[i] == '-') ++i;
    if (i >= s.size()) return false;
    if (s[i] == '0') ++i;
    else if (s[i] >= '1' && s[i] <= '9') while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    else return false;
    if (i < s.size() && s[i] == '.') {
      ++i;
      if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    }
    const std::string text(s.substr(start, i - start));
    char* end = nullptr;
    *out = std::strtod(text.c_str(), &end);
    return end && *end == '\0' && std::isfinite(*out);
  }
  // Past a whole list or object, unread.
  bool skip() {
    size_t open = 0;
    std::string text;
    while (i < s.size()) {
      const char c = s[i];
      if (c == '"') {
        text.clear();
        if (!string(&text)) return false;
        continue;
      }
      ++i;
      if (c == '{' || c == '[') ++open;
      else if ((c == '}' || c == ']') && --open == 0) return true;
    }
    return false;
  }
  bool value(Value* v) {
    ws();
    if (i >= s.size()) return false;
    const char c = s[i];
    if (depth == 16) return loose && ((c == '{' || c == '[') ? skip() : scalar(v));
    ++depth;
    bool ok = false;
    if (c == '{') {
      v->type = Value::Type::Object;
      ++i;
      ws();
      if (i < s.size() && s[i] == '}') { ++i; ok = true; }
      else for (;;) {
        ws();
        std::string key;
        if (!string(&key)) break;
        ws();
        if (i >= s.size() || s[i++] != ':') break;
        Value member;
        if (!value(&member)) break;
        v->object.emplace_back(std::move(key), std::move(member));
        ws();
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        if (i < s.size() && s[i] == '}') { ++i; ok = true; }
        break;
      }
    } else if (c == '[') {
      v->type = Value::Type::Array;
      ++i;
      ws();
      if (i < s.size() && s[i] == ']') { ++i; ok = true; }
      else for (;;) {
        Value item;
        if (!value(&item)) break;
        v->array.push_back(std::move(item));
        ws();
        if (i < s.size() && s[i] == ',') { ++i; continue; }
        if (i < s.size() && s[i] == ']') { ++i; ok = true; }
        break;
      }
    } else {
      ok = scalar(v);
    }
    --depth;
    return ok;
  }
  bool scalar(Value* v) {
    const char c = s[i];
    bool ok = false;
    if (c == '"') {
      v->type = Value::Type::String;
      ok = string(&v->string);
    } else if (c == 't' || c == 'f') {
      v->type = Value::Type::Bool;
      v->boolean = c == 't';
      ok = lit(c == 't' ? "true" : "false");
    } else if (c == 'n') {
      ok = lit("null");
    } else {
      v->type = Value::Type::Number;
      ok = number(&v->number);
    }
    return ok;
  }
};
}  // namespace

const Value* Value::get(std::string_view key) const {
  if (type != Type::Object) return nullptr;
  for (const auto& [k, v] : object)
    if (k == key) return &v;
  return nullptr;
}
std::optional<std::string> Value::str(std::string_view key) const {
  const Value* v = get(key);
  if (!v || v->type != Type::String) return std::nullopt;
  return v->string;
}
std::optional<double> Value::num(std::string_view key) const {
  const Value* v = get(key);
  if (!v || v->type != Type::Number) return std::nullopt;
  return v->number;
}
std::optional<bool> Value::flag(std::string_view key) const {
  const Value* v = get(key);
  if (!v || v->type != Type::Bool) return std::nullopt;
  return v->boolean;
}
std::optional<int64_t> Value::integer(std::string_view key, int64_t min, int64_t max) const {
  const auto n = num(key);
  if (!n || *n != std::floor(*n) || *n < double(min) || *n > double(max)) return std::nullopt;
  return int64_t(*n);
}

static std::optional<Value> whole(std::string_view text, bool loose) {
  Parser p{text};
  p.loose = loose;
  Value v;
  if (!p.value(&v)) return std::nullopt;
  p.ws();
  if (p.i != text.size()) return std::nullopt;
  return v;
}
std::optional<Value> parse(std::string_view text) {
  return text.size() > 65536 ? std::nullopt : whole(text, false);
}
std::optional<Value> parseLoose(std::string_view text) {
  return text.size() > 2 * 1024 * 1024 ? std::nullopt : whole(text, true);
}

std::string quote(std::string_view s) {
  static const char digits[] = "0123456789abcdef";
  std::string out = "\"";
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c < 0x20) { out += "\\u00"; out += digits[c >> 4]; out += digits[c & 15]; }
    else out += char(c);
  }
  out += '"';
  return out;
}
}  // namespace yglink::json
