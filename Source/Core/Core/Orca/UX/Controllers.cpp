// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Orca/UX/Controllers.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <picojson.h>

#include "Common/StringUtil.h"
#include "Core/Orca/SafeJson.h"
#include "InputCommon/GCAdapter.h"

namespace Orca::UX
{
namespace
{
// A real snapshot is a few KB.
constexpr size_t MAX_EVENT_BYTES = 64 * 1024;

// picojson has no nesting limit and aborts on a number that overflows a double. Snapshots nest
// four deep and use short numbers, so reject anything deeper or longer before parsing.
bool SafeToParse(std::string_view text, size_t max_bytes = MAX_EVENT_BYTES)
{
  if (text.size() > max_bytes)
    return false;
  int depth = 0;
  size_t number_length = 0, exponent_digits = 0;
  bool in_exponent = false;
  for (size_t i = 0; i < text.size(); ++i)
  {
    const char c = text[i];
    if (c == '"')
    {
      for (++i; i < text.size() && text[i] != '"'; ++i)
      {
        if (text[i] == '\\')
          ++i;
      }
      number_length = 0;
      in_exponent = false;
      continue;
    }
    const bool numeric = (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' ||
                         ((c == 'e' || c == 'E') && number_length > 0);
    if (!numeric)
    {
      number_length = 0;
      in_exponent = false;
    }
    else
    {
      if (++number_length > 40)
        return false;
      if (c == 'e' || c == 'E')
      {
        in_exponent = true;
        exponent_digits = 0;
      }
      else if (in_exponent && c >= '0' && c <= '9' && ++exponent_digits > 2)
      {
        return false;
      }
    }
    if (c == '[' || c == '{')
    {
      if (++depth > 8)
        return false;
    }
    else if (c == ']' || c == '}')
    {
      --depth;
    }
  }
  return true;
}

const picojson::value* Field(const picojson::object& o, const char* key)
{
  const auto it = o.find(key);
  return it == o.end() ? nullptr : &it->second;
}

std::optional<double> Number(const picojson::object& o, const char* key, double lo, double hi)
{
  const picojson::value* v = Field(o, key);
  if (!v || !v->is<double>())
    return std::nullopt;
  const double d = v->get<double>();
  if (!std::isfinite(d) || d < lo || d > hi)
    return std::nullopt;
  return d;
}

std::optional<int> Integer(const picojson::object& o, const char* key, int lo, int hi)
{
  const auto d = Number(o, key, lo, hi);
  if (!d || *d != std::floor(*d))
    return std::nullopt;
  return static_cast<int>(*d);
}

std::optional<bool> Bool(const picojson::object& o, const char* key)
{
  const picojson::value* v = Field(o, key);
  if (!v || !v->is<bool>())
    return std::nullopt;
  return v->get<bool>();
}

template <size_t N>
bool Bytes(const picojson::object& o, const char* key, std::array<u8, N>* out)
{
  const picojson::value* v = Field(o, key);
  if (!v || !v->is<picojson::array>() || v->get<picojson::array>().size() != N)
    return false;
  const auto& a = v->get<picojson::array>();
  for (size_t i = 0; i < N; ++i)
  {
    if (!a[i].is<double>())
      return false;
    const double d = a[i].get<double>();
    if (!(d >= 0 && d <= 255) || d != std::floor(d))
      return false;
    (*out)[i] = static_cast<u8>(d);
  }
  return true;
}

std::optional<AdapterPort> ParsePort(const picojson::value& v, int expected_port)
{
  if (!v.is<picojson::object>())
    return std::nullopt;
  const auto& o = v.get<picojson::object>();
  AdapterPort p;
  const auto port = Integer(o, "port", 0, 3);
  const auto seat = Integer(o, "seat", 0, 3);
  const auto connected = Bool(o, "connected");
  const auto buttons = Integer(o, "buttons", 0, 4095);
  const picojson::value* type = Field(o, "type");
  if (!port || *port != expected_port || !seat || !connected || !buttons || !type)
    return std::nullopt;
  if (type->is<picojson::null>())
  {
    if (*connected)
      return std::nullopt;
  }
  else if (type->is<std::string>() && *connected &&
           (type->get<std::string>() == "wired" || type->get<std::string>() == "wireless"))
  {
    p.wireless = type->get<std::string>() == "wireless";
  }
  else
  {
    return std::nullopt;
  }
  if (!Bytes(o, "axes", &p.axes) || !Bytes(o, "triggers", &p.triggers) ||
      !Bytes(o, "origin", &p.origin))
  {
    return std::nullopt;
  }
  p.port = *port;
  p.seat = *seat;
  p.connected = *connected;
  p.buttons = static_cast<u16>(*buttons);
  return p;
}

// nullopt if malformed. A pad without the standard mapping gets index -1 and is skipped.
std::optional<StandardPad> ParsePad(const picojson::value& v, bool stable_pads)
{
  if (!v.is<picojson::object>())
    return std::nullopt;
  const auto& o = v.get<picojson::object>();
  const auto index = Integer(o, "index", 0, 15);
  const picojson::value* mapping = Field(o, "mapping");
  const picojson::value* axes = Field(o, "axes");
  const picojson::value* buttons = Field(o, "buttons");
  if (!index || !mapping || !mapping->is<std::string>() || !axes ||
      !axes->is<picojson::array>() || !buttons || !buttons->is<picojson::array>() ||
      axes->get<picojson::array>().size() > 64 || buttons->get<picojson::array>().size() > 64)
  {
    return std::nullopt;
  }
  StandardPad pad;
  pad.seat = Integer(o, "seat", 0, 3);
  if (stable_pads && Bool(o, "virtual").value_or(false))
    pad.id = "virtual";
  if (mapping->get<std::string>() != "standard")
  {
    pad.index = -1;
    return pad;
  }
  const auto& a = axes->get<picojson::array>();
  const auto& b = buttons->get<picojson::array>();
  if (a.size() != 4 || b.size() != 17)
    return std::nullopt;
  for (size_t i = 0; i < 4; ++i)
  {
    if (!a[i].is<double>() || !(std::abs(a[i].get<double>()) <= 1))
      return std::nullopt;
    pad.axes[i] = static_cast<float>(a[i].get<double>());
  }
  for (size_t i = 0; i < 17; ++i)
  {
    if (!b[i].is<picojson::object>())
      return std::nullopt;
    const auto& button = b[i].get<picojson::object>();
    const auto value = Number(button, "value", 0, 1);
    const auto pressed = Bool(button, "pressed");
    if (!value || !pressed)
      return std::nullopt;
    pad.buttons[i] = static_cast<float>(*value);
    pad.pressed[i] = *pressed;
  }
  pad.index = *index;
  return pad;
}

u8 ClampByte(int v)
{
  return static_cast<u8>(std::clamp(v, 0, 255));
}

// The byte of an 8-bit axis (0..255, resting at 128), if `v` came from one. Box controllers (B0XX,
// HayBox) send exact GameCube stick bytes: over DInput as an 8-bit HID axis, which the OS scales to
// SDL's int16 as 257 * byte - 32768 (IOKit and DirectInput both map 0..255 linearly), and over
// XInput as 257 * (byte - 128) + 128 (HayBox): both 128 above a multiple of 257. The helper sends
// int16 / 32767 (/ 32768 below zero); a negated axis (SDL's XInput Y, an axis inverted in the
// Controls panel) lands on 129 instead. On that lattice floor((s + 32768) / 257) is the byte the
// device sent (the mirrored byte when negated), where 128 + lround(127 * v) comes out one unit
// short of every leftward and downward push. Analog sticks (16-bit, centred on 0) are off the
// lattice but for one value in 257, which then moves by at most one unit.
std::optional<int> EightBitAxis(float v)
{
  for (const double scale : {32767.0, 32768.0})
  {
    const double s = static_cast<double>(v) * scale;
    const double whole = std::round(s);
    // A float holds the helper's value to within 0.002 of an int16 step.
    if (std::abs(s - whole) > 0.004)
      continue;
    const int i = static_cast<int>(whole);
    const int m = ((i % 257) + 257) % 257;
    if (m == 128 || m == 129)
      return (i + 32768) / 257;  // i + 32768 >= 0: floor
  }
  return std::nullopt;
}

// -1..1 to a GameCube axis byte around `centre`; `invert` for Y (the pad's down is the GC's -).
// Never 0: a full push is 1..255 either way, as before.
u8 AxisByte(float v, bool invert)
{
  if (!std::isfinite(v))
    return GCPadStatus::MAIN_STICK_CENTER_X;
  const float c = std::clamp(v, -1.0f, 1.0f);
  if (const auto byte = EightBitAxis(c))
    return static_cast<u8>(std::clamp(invert ? 255 - *byte : *byte, 1, 255));
  const float s = invert ? -c : c;
  return ClampByte(GCPadStatus::MAIN_STICK_CENTER_X +
                   static_cast<int>(std::lround(s * GCPadStatus::MAIN_STICK_RADIUS)));
}

// A standard pad's C-stick inside this radius (of a full push, both axes together) reads as
// centred. Brawl takes a new C-stick attack only once the C-stick is back at neutral: resting 5
// units (4%) off centre, every C-stick smash and aerial after the first is ignored (4 units off is
// still neutral), and analog sticks often rest that far off. The adapter's controllers get their
// rest as their origin (the app's helper); a standard pad has none, hence this (a little under the
// 0.265 XInput recommends for a right stick). Outside it nothing is rescaled: flicks and a box
// controller's exact C-stick values reach the game as before. Only the local player's bytes change.
constexpr float C_STICK_DEAD_ZONE = 0.2f;

// W3C standard gamepad button indices.
enum StandardButton
{
  SOUTH = 0,
  EAST = 1,
  WEST = 2,
  NORTH = 3,
  LEFT_BUMPER = 4,
  RIGHT_BUMPER = 5,
  LEFT_TRIGGER = 6,
  RIGHT_TRIGGER = 7,
  START = 9,
  DPAD_UP = 12,
  DPAD_DOWN = 13,
  DPAD_LEFT = 14,
  DPAD_RIGHT = 15,
};

// A trigger's digital L/R (shield, air dodge) from half its travel, as in Dolphin. A GameCube
// trigger clicks only at the end, but most pads' triggers are shorter, softer and never pulled all
// the way.
constexpr float TRIGGER_CLICK = 0.5f;
}  // namespace

bool SafeJson(std::string_view text)
{
  return SafeToParse(text);
}

bool SafeJson(std::string_view text, size_t max_bytes)
{
  return SafeToParse(text, max_bytes);
}

std::optional<Snapshot> ParseSnapshotEvent(std::string_view json)
{
  if (!SafeToParse(json))
    return std::nullopt;
  picojson::value root;
  if (!Json::ParseJson(std::string(json), &root, Json::NumberPolicy::Finite))
    return std::nullopt;
  return ParseSnapshotEvent(root);
}

std::optional<Snapshot> ParseSnapshotEvent(const picojson::value& root)
{
  if (!root.is<picojson::object>())
    return std::nullopt;
  const auto& event = root.get<picojson::object>();
  const picojson::value* type = Field(event, "type");
  const picojson::value* body = Field(event, "snapshot");
  if (!type || !type->is<std::string>() || type->get<std::string>() != "controllers" || !body ||
      !body->is<picojson::object>())
  {
    return std::nullopt;
  }
  const auto& o = body->get<picojson::object>();
  constexpr double MAX_SAFE = 9007199254740991.0;
  const auto schema = Integer(o, "schema", 1, 1);
  const auto sequence = Number(o, "sequence", 0, MAX_SAFE);
  const auto sent_at = Number(o, "sentAt", 0, MAX_SAFE);
  const auto received_at = Number(o, "receivedAt", 0, MAX_SAFE);
  const auto owned = Bool(o, "owned");
  const auto suspended = Bool(o, "suspended");
  const picojson::value* session = Field(o, "session");
  const picojson::value* ports = Field(o, "ports");
  const picojson::value* pads = Field(o, "pads");
  if (!session || !session->is<std::string>() || session->get<std::string>().size() > 128 ||
      !schema || !sequence || !sent_at || !received_at || !owned || !suspended || !ports ||
      !ports->is<picojson::array>() || !pads || !pads->is<picojson::array>())
  {
    return std::nullopt;
  }
  Snapshot s;
  s.session = session->get<std::string>();
  s.sequence = static_cast<u64>(*sequence);
  s.sent_at = *sent_at;
  s.received_at = *received_at;
  s.owned = *owned;
  s.suspended = *suspended;
  const auto& port_list = ports->get<picojson::array>();
  if (port_list.size() != (s.owned ? 4u : 0u))
    return std::nullopt;
  for (size_t i = 0; i < port_list.size(); ++i)
  {
    const auto port = ParsePort(port_list[i], static_cast<int>(i));
    if (!port)
      return std::nullopt;
    s.ports.push_back(*port);
  }
  const auto& pad_list = pads->get<picojson::array>();
  if (pad_list.size() > 16)
    return std::nullopt;
  s.stable_pads = Bool(o, "stablePads").value_or(false);
  for (const picojson::value& v : pad_list)
  {
    const auto pad = ParsePad(v, s.stable_pads);
    if (!pad)
      return std::nullopt;
    if (pad->index >= 0)
      s.pads.push_back(*pad);
  }
  if (!s.stable_pads)
    std::ranges::sort(s.pads, {}, &StandardPad::index);
  return s;
}

std::optional<Snapshot> ParsePadsLine(std::string_view line)
{
  constexpr std::string_view PREFIX = "yg-pads ";
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  if (!line.starts_with(PREFIX))
    return std::nullopt;
  line.remove_prefix(PREFIX.size());
  picojson::value root;
  if (!SafeToParse(line) ||
      !Json::ParseJson(std::string(line), &root, Json::NumberPolicy::Finite) ||
      !root.is<picojson::object>())
  {
    return std::nullopt;
  }
  const auto& o = root.get<picojson::object>();
  const auto seq = Number(o, "seq", 0, 9007199254740991.0);
  const picojson::value* pads = Field(o, "pads");
  if (!seq || *seq != std::floor(*seq) || !pads || !pads->is<picojson::array>() ||
      pads->get<picojson::array>().size() > 4)
  {
    return std::nullopt;
  }
  // native-pad-relay.ts BUTTON_BITS: the bit of each W3C standard button, LT and RT apart.
  constexpr std::array<u16, 17> BITS{0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0, 0, 0x0020,
                                     0x0010, 0x0040, 0x0080, 0x0001, 0x0002, 0x0004, 0x0008, 0};
  // The relay's int16 back to -1..1: it scales by 32768 below zero and 32767 above.
  const auto axis = [](int v) { return v < 0 ? v / 32768.0f : v / 32767.0f; };
  Snapshot s;
  s.session = "yg-pads";
  s.sequence = static_cast<u64>(*seq);
  s.held = true;
  for (const picojson::value& v : pads->get<picojson::array>())
  {
    if (!v.is<picojson::object>())
      return std::nullopt;
    const auto& p = v.get<picojson::object>();
    const auto slot = Integer(p, "slot", 0, 3);
    const auto b = Integer(p, "b", 0, 0xFFFF);
    const auto lx = Integer(p, "lx", -32768, 32767), ly = Integer(p, "ly", -32768, 32767);
    const auto rx = Integer(p, "rx", -32768, 32767), ry = Integer(p, "ry", -32768, 32767);
    const auto lt = Integer(p, "lt", 0, 255), rt = Integer(p, "rt", 0, 255);
    if (!slot || !b || !lx || !ly || !rx || !ry || !lt || !rt)
      return std::nullopt;
    bool remote = false;
    if (const picojson::value* r = Field(p, "remote"))
    {
      if (!r->is<bool>())
        return std::nullopt;
      remote = r->get<bool>();
    }
    if (std::ranges::any_of(s.pads, [&](const StandardPad& other) {
          return other.index == *slot && other.remote == remote;
        }))
    {
      return std::nullopt;
    }
    StandardPad pad;
    pad.index = *slot;
    pad.seat = *slot;
    pad.remote = remote;
    if (const picojson::value* id = Field(p, "id"); id && id->is<std::string>())
      pad.id = id->get<std::string>().substr(0, 64);
    // A friend's pad is named in Orca's own lines (`orca seats ... remote:<id>`): only a short,
    // plain id, never cut.
    if (remote)
    {
      const picojson::value* id = Field(p, "id");
      const auto plain = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '.' || c == '_' || c == ':' || c == '-';
      };
      if (!id || !id->is<std::string>() || id->get<std::string>().empty() ||
          id->get<std::string>().size() > 64 || !std::ranges::all_of(id->get<std::string>(), plain))
      {
        return std::nullopt;
      }
    }
    if (const picojson::value* name = Field(p, "name"); name && name->is<std::string>())
      pad.name = name->get<std::string>().substr(0, 128);
    if (const picojson::value* kind = Field(p, "kind"); kind && kind->is<std::string>())
      pad.kind = kind->get<std::string>().substr(0, 16);
    pad.axes = {axis(*lx), -axis(*ly), axis(*rx), -axis(*ry)};
    for (size_t i = 0; i < BITS.size(); ++i)
    {
      pad.pressed[i] = BITS[i] != 0 && (*b & BITS[i]) != 0;
      pad.buttons[i] = pad.pressed[i] ? 1.0f : 0.0f;
    }
    pad.buttons[LEFT_TRIGGER] = static_cast<float>(*lt) / 255.0f;
    pad.buttons[RIGHT_TRIGGER] = static_cast<float>(*rt) / 255.0f;
    pad.pressed[LEFT_TRIGGER] = pad.buttons[LEFT_TRIGGER] >= TRIGGER_CLICK;
    pad.pressed[RIGHT_TRIGGER] = pad.buttons[RIGHT_TRIGGER] >= TRIGGER_CLICK;
    s.pads.push_back(pad);
  }
  std::sort(s.pads.begin(), s.pads.end(), [](const StandardPad& a, const StandardPad& b) {
    return a.index != b.index ? a.index < b.index : !a.remote && b.remote;
  });
  return s;
}

void AppPadOrder::ReadControls(std::string_view line)
{
  constexpr std::string_view PREFIX = "yg-controls ";
  if (!line.starts_with(PREFIX))
    return;
  line.remove_prefix(PREFIX.size());
  if (!line.empty() && line.back() == '\r')
    line.remove_suffix(1);
  picojson::value root;
  if (!SafeToParse(line) ||
      !Json::ParseJson(std::string(line), &root, Json::NumberPolicy::Finite) ||
      !root.is<picojson::object>())
  {
    return;
  }
  const picojson::value* first = Field(root.get<picojson::object>(), "first");
  m_first = first && first->is<std::string>() ? first->get<std::string>() : std::string();
  // "Xbox Controller (Vendor: 045e Product: 02ea)": the pads lines carry the name alone.
  m_first = m_first.substr(0, m_first.rfind(" (Vendor: "));
}

void AppPadOrder::Arrange(Snapshot* snapshot)
{
  auto& pads = snapshot->pads;
  // No pads may only be a gap between the app's reports: nothing is forgotten.
  if (pads.empty())
    return;
  ++m_line;
  // As far as a stick counts as a press (orca-controls.ts STICK_PICK).
  constexpr float STICK_PICK = 0.3f;
  const auto is_keyboard = [](const StandardPad& pad) { return pad.id == "virtual"; };
  const auto key = [](const StandardPad& pad) {
    return pad.id.empty() ? std::to_string(pad.index) : pad.id;
  };
  std::map<std::string, Pad> seen;
  // A friend's relayed pad (local ports only) is never this player's: it neither leads nor counts.
  for (const StandardPad& pad : pads)
  {
    if (is_keyboard(pad) || pad.remote)
      continue;
    u32 held = 0;
    for (size_t i = 0; i < pad.pressed.size(); ++i)
      held |= u32(pad.pressed[i]) << i;
    for (size_t i = 0; i < pad.axes.size(); ++i)
    {
      held |= u32(pad.axes[i] > STICK_PICK) << (17 + 2 * i);
      held |= u32(pad.axes[i] < -STICK_PICK) << (18 + 2 * i);
    }
    Pad next{held, 0};
    // A pad seen for the first time is not a press (a stick resting off-centre when plugged in).
    if (const auto before = m_pads.find(key(pad)); before != m_pads.end())
      next.pressed_at = (held & ~before->second.held) ? m_line : before->second.pressed_at;
    seen[key(pad)] = next;
  }
  // The keyboard alone (the pads' own report is late) is no reason to forget them.
  if (!seen.empty())
    m_pads = std::move(seen);

  const auto is_first = [this](const StandardPad& pad) {
    // The relay cuts a long name; a short one is whole.
    return !m_first.empty() && !pad.name.empty() &&
           (pad.name == m_first || (pad.name.size() >= 40 && m_first.starts_with(pad.name)));
  };
  const StandardPad* lead = nullptr;
  u64 best = 0;
  for (const StandardPad& pad : pads)
  {
    if (is_keyboard(pad) || pad.remote)
      continue;
    const u64 at = m_pads[key(pad)].pressed_at;
    if (at != 0 && is_first(pad))
    {
      lead = &pad;
      break;
    }
    if (at > best || (at == best && at != 0 && key(pad) == m_lead))
    {
      best = at;
      lead = &pad;
    }
  }
  if (lead)
    m_lead = key(*lead);
  const int lead_index = lead ? lead->index : -1;
  const auto rank = [&](const StandardPad& pad) {
    if (pad.remote)
      return 4;
    if (is_keyboard(pad))
    {
      const bool in_use =
          std::ranges::any_of(pad.pressed, [](bool b) { return b; }) ||
          std::ranges::any_of(pad.buttons, [](float v) { return v != 0; }) ||
          std::ranges::any_of(pad.axes, [](float v) { return v != 0; });
      return in_use ? 0 : 3;
    }
    return pad.index == lead_index ? 1 : 2;
  };
  std::ranges::stable_sort(pads, {}, rank);
}

GCPadStatus NeutralPad()
{
  return GCPadStatus{};
}

GCPadStatus MapAdapterPort(const AdapterPort& port)
{
  // Rebuild the port's 9 wire bytes (only byte 2's low nibble is used).
  const std::array<u8, 9> wire{port.wireless ? u8(0x20) : u8(0x10),
                               static_cast<u8>(port.buttons & 0xFF),
                               static_cast<u8>((port.buttons >> 8) & 0x0F),
                               port.axes[0],
                               port.axes[1],
                               port.axes[2],
                               port.axes[3],
                               port.triggers[0],
                               port.triggers[1]};
  GCPadStatus pad = GCAdapter::DecodeChannel(wire.data());
  const auto centred = [](u8 raw, u8 origin, u8 centre) {
    return ClampByte(int(raw) - int(origin) + int(centre));
  };
  pad.stickX = centred(pad.stickX, port.origin[0], GCPadStatus::MAIN_STICK_CENTER_X);
  pad.stickY = centred(pad.stickY, port.origin[1], GCPadStatus::MAIN_STICK_CENTER_Y);
  pad.substickX = centred(pad.substickX, port.origin[2], GCPadStatus::C_STICK_CENTER_X);
  pad.substickY = centred(pad.substickY, port.origin[3], GCPadStatus::C_STICK_CENTER_Y);
  pad.triggerLeft = centred(pad.triggerLeft, port.origin[4], 0);
  pad.triggerRight = centred(pad.triggerRight, port.origin[5], 0);
  pad.isConnected = true;
  return pad;
}

GCPadStatus MapStandardPad(const StandardPad& pad)
{
  GCPadStatus status;
  const auto held = [&pad](int i) { return pad.pressed[i] || pad.buttons[i] >= 0.5f; };
  if (held(SOUTH))
    status.button |= PAD_BUTTON_A;
  if (held(WEST))
    status.button |= PAD_BUTTON_B;
  if (held(EAST))
    status.button |= PAD_BUTTON_X;
  if (held(NORTH))
    status.button |= PAD_BUTTON_Y;
  if (held(LEFT_BUMPER) || held(RIGHT_BUMPER))
    status.button |= PAD_TRIGGER_Z;
  if (held(START))
    status.button |= PAD_BUTTON_START;
  if (held(DPAD_UP))
    status.button |= PAD_BUTTON_UP;
  if (held(DPAD_DOWN))
    status.button |= PAD_BUTTON_DOWN;
  if (held(DPAD_LEFT))
    status.button |= PAD_BUTTON_LEFT;
  if (held(DPAD_RIGHT))
    status.button |= PAD_BUTTON_RIGHT;
  const auto trigger = [&pad](int i) {
    // A digital trigger reports 0 or 1; an analog one its travel.
    const float v = std::max(pad.buttons[i], pad.pressed[i] && pad.buttons[i] == 0 ? 1.0f : 0.0f);
    return std::clamp(v, 0.0f, 1.0f);
  };
  const float left = trigger(LEFT_TRIGGER), right = trigger(RIGHT_TRIGGER);
  status.triggerLeft = ClampByte(static_cast<int>(std::lround(left * 255)));
  status.triggerRight = ClampByte(static_cast<int>(std::lround(right * 255)));
  if (left >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_L;
  if (right >= TRIGGER_CLICK)
    status.button |= PAD_TRIGGER_R;
  status.stickX = AxisByte(pad.axes[0], false);
  status.stickY = AxisByte(pad.axes[1], true);
  const float cx = pad.axes[2], cy = pad.axes[3];
  if (cx * cx + cy * cy >= C_STICK_DEAD_ZONE * C_STICK_DEAD_ZONE)
  {
    status.substickX = AxisByte(cx, false);
    status.substickY = AxisByte(cy, true);
  }
  status.isConnected = true;
  return status;
}

std::string_view QuitChordOn(const StandardPad& pad)
{
  std::string name(pad.name);
  Common::ToLower(&name);
  const auto has = [&](std::string_view part) { return name.find(part) != std::string::npos; };
  // Sony's own pads can be named just "Wireless Controller"; Microsoft's say Xbox.
  const bool ps = pad.kind.empty() ? has("dualsense") || has("dualshock") || has("playstation") ||
                                         has("ps3") || has("ps4") || has("ps5") ||
                                         name == "wireless controller" :
                                     pad.kind == "ps";
  if (ps)
  {
    const bool ps3 = has("ps3") || has("dualshock 3");
    return ps3 ? "L2 + R2 + Cross + Start" : "L2 + R2 + Cross + Options";
  }
  if (pad.kind.empty() ? has("xbox") : pad.kind == "xbox")
    return has("360") ? "LT + RT + A + Start" : "LT + RT + A + Menu";
  // The lower button, which plays as A, is marked B.
  if (pad.kind.empty() ? has("nintendo switch") || has("switch pro") : pad.kind == "switch")
    return "ZL + ZR + B + Plus";
  return "L + R + A + Start";
}

std::optional<LocalChoice> ChooseLocalPad(const Snapshot& snapshot, double age_ms)
{
  const bool stale = (!snapshot.held && !(age_ms <= STALE_MS)) || snapshot.suspended;
  if (snapshot.owned)
  {
    const AdapterPort* best = nullptr;
    for (const AdapterPort& p : snapshot.ports)
    {
      if (p.connected && (!best || p.seat < best->seat))
        best = &p;
    }
    if (best)
    {
      // Age of the last adapter report: helper clock until the snapshot, our clock after.
      const double report_age = snapshot.sent_at - snapshot.received_at + age_ms;
      const bool raw_stale = snapshot.received_at <= 0 || !(report_age <= STALE_MS);
      if (stale || raw_stale)
        return LocalChoice{PadSource::Adapter, best->port, NeutralPad(), true};
      return LocalChoice{PadSource::Adapter, best->port, MapAdapterPort(*best), false};
    }
  }
  if (!snapshot.pads.empty())
  {
    const StandardPad& pad = snapshot.pads.front();
    if (stale)
      return LocalChoice{PadSource::Gamepad, pad.index, NeutralPad(), true};
    return LocalChoice{PadSource::Gamepad, pad.index, MapStandardPad(pad), false};
  }
  return std::nullopt;
}
std::optional<LocalChoice> MenuPadOrder::Read(const Snapshot& s, double age_ms, Device device)
{
  const bool stale = s.suspended || (!s.held && !(age_ms <= STALE_MS));
  if (device.slot == STANDARD)
  {
    auto pad = s.pads.begin();
    if (device.index)
      pad = std::ranges::find(s.pads, *device.index, &StandardPad::index);
    else if (s.stable_pads)
      // A match locked before the app switched to stable indices keeps legacy index order.
      pad = std::ranges::min_element(s.pads, {}, &StandardPad::index);
    if (pad == s.pads.end())
      return std::nullopt;
    return LocalChoice{PadSource::Gamepad, pad->index, stale ? NeutralPad() : MapStandardPad(*pad),
                       stale};
  }
  if (s.owned)
  {
    for (const auto& port : s.ports)
    {
      if (!port.connected || port.port != device.slot)
        continue;
      const bool neutral = stale || s.received_at <= 0 ||
                           !(s.sent_at - s.received_at + age_ms <= STALE_MS);
      return LocalChoice{PadSource::Adapter, device.slot,
                         neutral ? NeutralPad() : MapAdapterPort(port), neutral};
    }
  }
  return std::nullopt;
}

// Buttons, stick directions and triggers held past their dead zones, one bit each.
static u32 HeldInputs(const GCPadStatus& pad)
{
  u32 down = pad.button & ~PAD_GET_ORIGIN;
  unsigned bit = 16;
  for (const u8 axis : {pad.stickX, pad.stickY, pad.substickX, pad.substickY})
  {
    down |= u32(axis < 89) << bit++;
    down |= u32(axis > 167) << bit++;
  }
  down |= u32(pad.triggerLeft >= 128) << 24;
  down |= u32(pad.triggerRight >= 128) << 25;
  return down;
}

void MenuPadOrder::Observe(const Snapshot& snapshot)
{
  // Keep the last index across an empty report, in case the match locks during an unplug.
  std::optional<int> index;
  if (snapshot.stable_pads)
  {
    if (!snapshot.pads.empty())
      index = snapshot.pads.front().index;
    else if (m_lead && m_lead->slot == STANDARD)
      index = m_lead->index;
  }
  // Record edges on arrival so even a press released between frame reads counts.
  // An idle port, stick noise, and a held input never reclaim the lead.
  for (int device = 0; device <= STANDARD; ++device)
  {
    const Device current{device, device == STANDARD ? index : std::nullopt};
    const auto choice = Read(snapshot, 0, current);
    if (!choice)
    {
      m_down[device] = 0;
      // A released keyboard can disappear entirely between presses. An idle
      // adapter is not a reason to forget that it was the last input.
      if (m_lead && m_lead->slot == device && device != STANDARD)
        m_lead.reset();
      continue;
    }
    if (choice->neutral)
      continue;
    const u32 down = HeldInputs(choice->pad);
    if (down & ~m_down[device])
      m_lead = current;
    m_down[device] = down;
  }
  if (!m_lead)
  {
    if (const auto first = ChooseLocalPad(snapshot, 0))
      m_lead = first->source == PadSource::Adapter ? Device{first->index, std::nullopt} :
                                                    Device{STANDARD, index};
  }
  else if (m_lead->slot == STANDARD)
    m_lead->index = index;
}

MenuPadOrder::Device MenuPadOrder::MatchDevice(const Snapshot& s, Device locked) const
{
  // Even a neutral read means the device is present. Suspension can hide the entire list.
  if (s.suspended || !m_lead ||
      (m_lead->slot == locked.slot && m_lead->index == locked.index) || Read(s, 0, locked))
    return locked;
  if (locked.slot != STANDARD && s.owned &&
      (s.received_at <= 0 || s.sent_at - s.received_at > STALE_MS))
    return locked;
  if (m_lead->slot == STANDARD)
  {
    // An unnumbered stream can't identify a replacement. Check unmapped buttons too.
    if (!m_lead->index || s.pads.empty() ||
        std::ranges::any_of(s.pads.front().pressed, [](bool down) { return down; }))
      return locked;
  }
  const auto next = Read(s, 0, *m_lead);
  if (!next || next->neutral || HeldInputs(next->pad) || next->pad.triggerLeft ||
      next->pad.triggerRight)
    return locked;
  return *m_lead;
}

namespace
{
struct SeatedPad
{
  LocalChoice choice;
  int seat;  // SharedPads::PORTS when the app gave none, KEYBOARD for the virtual pad
};

constexpr int FIRST_STANDARD = 4;
constexpr int KEYBOARD = SharedPads::PORTS + 1;

// Device `device` of SharedPads, or nullopt when it isn't plugged in.
std::optional<SeatedPad> ReadShared(const Snapshot& s, double age_ms, int device)
{
  const bool stale = s.suspended || (!s.held && !(age_ms <= STALE_MS));
  if (device < FIRST_STANDARD)
  {
    if (!s.owned)
      return std::nullopt;
    const auto port = std::ranges::find_if(
        s.ports, [&](const AdapterPort& p) { return p.connected && p.port == device; });
    if (port == s.ports.end())
      return std::nullopt;
    const bool neutral =
        stale || s.received_at <= 0 || !(s.sent_at - s.received_at + age_ms <= STALE_MS);
    return SeatedPad{
        {PadSource::Adapter, device, neutral ? NeutralPad() : MapAdapterPort(*port), neutral},
        port->seat};
  }
  const int index = device - FIRST_STANDARD;
  const auto pad = std::ranges::find_if(
      s.pads, [&](const StandardPad& p) { return !p.remote && p.index == index; });
  if (pad == s.pads.end())
    return std::nullopt;
  // The keyboard never takes player 1 from a controller.
  const int seat = pad->id == "virtual" ? KEYBOARD : pad->seat.value_or(SharedPads::PORTS);
  return SeatedPad{{PadSource::Gamepad, index, stale ? NeutralPad() : MapStandardPad(*pad), stale},
                   seat};
}
}  // namespace

void SharedPads::Observe(const Snapshot& snapshot)
{
  const int first = m_device[0];
  bool adapter_changed = false;
  std::array<int, PORTS> moves{-1, -1, -1, -1};  // device requesting each seat
  std::vector<std::pair<int, int>> waiting;  // seat, device: used, plugged in and without a port
  for (int device = 0; device < DEVICES; ++device)
  {
    const auto pad = ReadShared(snapshot, 0, device);
    if (device < FIRST_STANDARD && pad.has_value() != m_seat[device].has_value())
      adapter_changed = true;
    if (!pad)
    {
      m_seat[device].reset();
      m_down[device] = 0;
      continue;
    }
    const auto previous = std::exchange(m_seat[device], pad->seat);
    if (!pad->choice.neutral)
    {
      const u32 down = HeldInputs(pad->choice.pad);
      m_used[device] |= (down & ~m_down[device]) != 0;
      m_down[device] = down;
    }
    if (!m_used[device])
      continue;
    if (std::ranges::find(m_device, device) == m_device.end())
      waiting.emplace_back(pad->seat, device);
    // Compare with the app's last seat, not our port: a displaced pad mustn't swap back.
    else if (previous && *previous != pad->seat && pad->seat < PORTS)
      moves[pad->seat] = device;
  }
  for (int seat = 0; seat < PORTS; ++seat)
  {
    const int device = moves[seat];
    // Disconnecting an adapter can restore its default seats without a player choosing them.
    if (device < 0 || (adapter_changed && device < FIRST_STANDARD))
      continue;
    std::swap(*std::ranges::find(m_device, device), m_device[seat]);
  }
  if ((!m_shared && waiting.size() < 2) || (waiting.empty() && first == m_device[0]))
    return;
  std::ranges::sort(waiting);
  for (const auto& [seat, device] : waiting)
  {
    // Within either group prefer the app's seat, then the lowest port.
    const auto pick = [&](auto available) {
      if (seat < PORTS && available(m_device[seat]))
        return seat;
      for (int port = seat == KEYBOARD ? 1 : 0; port < PORTS; ++port)
      {
        if (available(m_device[port]))
          return port;
      }
      return PORTS;
    };
    // Start with P1. Then replace a missing controller before opening another port.
    int port = m_shared ? pick([&](int owner) { return owner >= 0 && !m_seat[owner]; }) : 0;
    if (port == PORTS)
      port = pick([](int owner) { return owner < 0; });
    m_shared = true;
    // A displaced or extra device must be pressed again before taking somebody's place.
    if (port == PORTS)
    {
      m_used[device] = false;
      continue;
    }
    if (m_device[port] >= 0)
      m_used[m_device[port]] = false;
    m_device[port] = device;
  }

  // A move away from P1 must leave a controller there. An ordinary unplug stays neutral.
  const auto controller = [&](int device) {
    return device >= 0 && m_seat[device] && *m_seat[device] != KEYBOARD;
  };
  if (first != m_device[0] && !controller(m_device[0]))
  {
    auto next = std::ranges::find_if(m_device, [&](int d) { return d != first && controller(d); });
    if (next == m_device.end())
      next = std::ranges::find_if(m_device, controller);
    if (next != m_device.end())
      std::swap(*next, m_device[0]);
  }
}

u8 SharedPads::Ports() const
{
  u8 ports = 0;
  for (int port = 0; port < PORTS; ++port)
    ports |= (m_device[port] >= 0) << port;
  return ports;
}

std::array<std::optional<LocalChoice>, SharedPads::PORTS> SharedPads::Read(const Snapshot& snapshot,
                                                                           double age_ms) const
{
  std::array<std::optional<LocalChoice>, PORTS> choices{};
  for (int port = 0; port < PORTS; ++port)
  {
    const int device = m_device[port];
    if (device < 0)
      continue;
    if (const auto pad = ReadShared(snapshot, age_ms, device))
      choices[port] = pad->choice;
    else if (device < FIRST_STANDARD)
      choices[port] = LocalChoice{PadSource::Adapter, device, NeutralPad(), true};
    else
      choices[port] = LocalChoice{PadSource::Gamepad, device - FIRST_STANDARD, NeutralPad(), true};
  }
  return choices;
}

std::optional<LocalTeamPads> LocalTeamPads::Pin(const SharedPads& shared, const Snapshot& snapshot,
                                                double age_ms)
{
  LocalTeamPads pair;
  size_t count = 0;
  std::array<int, 2> seats{};
  for (const auto& choice : shared.Read(snapshot, age_ms))
  {
    if (!choice)
      continue;
    const int device = choice->index + (choice->source == PadSource::Adapter ? 0 : FIRST_STANDARD);
    const auto pad = ReadShared(snapshot, age_ms, device);
    if (pad && pad->seat == KEYBOARD)
      continue;
    if (!pad || choice->neutral)
      return {};
    auto& selected = pair.m_devices[count];
    selected.index = device;
    if (choice->source == PadSource::Gamepad)
    {
      const auto it = std::ranges::find(snapshot.pads, choice->index, &StandardPad::index);
      if (it == snapshot.pads.end() || (!snapshot.stable_pads && !snapshot.held))
        return {};
      selected.id = it->id;
    }
    seats[count] = pad->seat;
    if (++count == 2)
      break;
  }
  if (count != 2)
    return {};
  // A single explicit P2 pick leaves P1 to the unassigned controller.
  if ((seats[0] == 1 && seats[1] >= SharedPads::PORTS) ||
      (seats[1] == 0 && seats[0] >= SharedPads::PORTS))
    std::swap(pair.m_devices[0], pair.m_devices[1]);
  return pair;
}

LocalChoice LocalTeamPads::Read(const Snapshot& snapshot, double age_ms, int ordinal) const
{
  const auto& device = m_devices.at(ordinal);
  const bool adapter = device.index < FIRST_STANDARD;
  const int index = adapter ? device.index : device.index - FIRST_STANDARD;
  const LocalChoice neutral{adapter ? PadSource::Adapter : PadSource::Gamepad, index, NeutralPad(), true};
  if (!adapter)
  {
    const auto pad = std::ranges::find(snapshot.pads, index, &StandardPad::index);
    if ((!snapshot.stable_pads && !snapshot.held) || pad == snapshot.pads.end() ||
        pad->id != device.id || pad->remote)
      return neutral;
  }
  const auto pad = ReadShared(snapshot, age_ms, device.index);
  return pad ? pad->choice : neutral;
}

std::array<std::optional<LocalChoice>, MAX_LOCAL> ChooseLocalPads(const Snapshot& snapshot,
                                                               double age_ms, int n)
{
  std::array<std::optional<LocalChoice>, MAX_LOCAL> choices{};
  if (n == 1)
  {
    choices[0] = ChooseLocalPad(snapshot, age_ms);
    return choices;
  }
  const bool stale = (!snapshot.held && !(age_ms <= STALE_MS)) || snapshot.suspended;
  for (int ordinal = 0; ordinal < std::clamp(n, 0, MAX_LOCAL); ++ordinal)
  {
    const AdapterPort* adapter = nullptr;
    bool ambiguous = false;
    if (snapshot.owned)
      for (const auto& port : snapshot.ports)
        if (port.connected && port.seat == ordinal)
        {
          ambiguous |= adapter != nullptr;
          adapter = &port;
        }
    if (ambiguous)
      continue;
    if (adapter)
    {
      const double report_age = snapshot.sent_at - snapshot.received_at + age_ms;
      const bool neutral = stale || snapshot.received_at <= 0 || !(report_age <= STALE_MS);
      choices[ordinal] = LocalChoice{PadSource::Adapter, adapter->port,
          neutral ? NeutralPad() : MapAdapterPort(*adapter), neutral};
    }
    else
    {
      const StandardPad* assigned = nullptr;
      for (const auto& pad : snapshot.pads)
        if (pad.seat == ordinal)
        {
          ambiguous |= assigned != nullptr;
          assigned = &pad;
        }
      if (assigned && !ambiguous)
        choices[ordinal] = LocalChoice{PadSource::Gamepad, assigned->index,
            stale ? NeutralPad() : MapStandardPad(*assigned), stale};
    }
    for (int previous = 0; previous < ordinal; ++previous)
      if (choices[ordinal] && choices[previous] &&
          choices[ordinal]->source == choices[previous]->source &&
          choices[ordinal]->index == choices[previous]->index)
        choices[ordinal].reset();
  }
  return choices;
}
}  // namespace Orca::UX
