// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/Omc/Signing.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <system_error>
#include <vector>

#include <mbedtls/platform_util.h>
#include <picojson.h>

#include "Common/ScopeGuard.h"
#include "Common/StringUtil.h"
#include "omc/identity.h"

namespace Omc::Signing
{
namespace
{
namespace fs = std::filesystem;

// An identity, with the bytes its vouchers point to.
struct Owned
{
  ~Owned() { mbedtls_platform_zeroize(&me.session, sizeof(me.session)); }

  omc_identity me{};
  std::array<std::vector<u8>, OMC_MAX_PORTS * OMC_MAX_VOUCHERS> vouchers;
  std::vector<u8> ticket;
};

std::string Hex(std::span<const u8> bytes)
{
  static constexpr char DIGITS[] = "0123456789abcdef";
  std::string out;
  for (const u8 b : bytes)
  {
    out += DIGITS[b >> 4];
    out += DIGITS[b & 15];
  }
  return out;
}

bool Unhex(std::string_view hex, u8* out, size_t len)
{
  if (hex.size() != len * 2)
    return false;
  for (size_t i = 0; i < len; ++i)
  {
    const char* const at = hex.data() + i * 2;
    if (std::from_chars(at, at + 2, out[i], 16).ptr != at + 2)
      return false;
  }
  return true;
}

std::optional<picojson::object> Parse(std::string_view json)
{
  picojson::value value;
  std::string error;
  picojson::parse(value, json.begin(), json.end(), &error);
  if (!error.empty() || !value.is<picojson::object>())
    return std::nullopt;
  return value.get<picojson::object>();
}

std::string Text(const picojson::object& object, const char* key)
{
  const auto it = object.find(key);
  return it != object.end() && it->second.is<std::string>() ? it->second.get<std::string>() : "";
}

// A copy of `from`'s seats and vouchers, with `from`'s session key. `renew`: a new nonce. `ticket`:
// a matchmaker's signed ticket to carry, or empty for none.
std::shared_ptr<const omc_identity> Copy(const omc_identity& from, bool renew,
                                         std::span<const u8> ticket = {})
{
  auto out = std::make_shared<Owned>();
  if (renew && omc_identity_new(&out->me, &from.session) != 0)
    return nullptr;
  if (!renew)
    out->me = from;
  out->me.n_seats = std::clamp(from.n_seats, 0, OMC_MAX_PORTS);
  out->ticket.assign(ticket.begin(), ticket.end());
  out->me.ticket = out->ticket.empty() ? nullptr : out->ticket.data();
  out->me.ticket_len = out->ticket.size();
  for (int i = 0; i < out->me.n_seats; ++i)
  {
    omc_seat& seat = out->me.seats[i];
    seat = from.seats[i];
    seat.n_vouchers = std::clamp(seat.n_vouchers, 0, OMC_MAX_VOUCHERS);
    for (int v = 0; v < seat.n_vouchers; ++v)
    {
      const auto* const bytes = static_cast<const u8*>(from.seats[i].voucher[v]);
      auto& kept = out->vouchers[i * OMC_MAX_VOUCHERS + v];
      kept.assign(bytes, bytes + from.seats[i].voucher_len[v]);
      seat.voucher[v] = kept.data();
    }
  }
  return {out, &out->me};
}

std::optional<std::string> ReadFile(const fs::path& path)
{
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return std::nullopt;
  return std::string(std::istreambuf_iterator<char>(in), {});
}

// Written whole, or not at all. Only this user may read it.
bool WriteFile(const fs::path& path, std::string_view text)
{
  std::error_code error;
  fs::create_directories(path.parent_path(), error);
  fs::path fresh = path;
  fresh += ".new";
  {
    std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
    if (!out)
      return false;
    fs::permissions(fresh, fs::perms::owner_read | fs::perms::owner_write, error);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!out.flush())
      return false;
  }
  fs::rename(fresh, path, error);
  if (!error)
    return true;
  fs::remove(fresh, error);
  return false;
}

}  // namespace

std::shared_ptr<const omc_identity> Renew(const omc_identity& from)
{
  return Copy(from, true);
}

std::shared_ptr<const omc_identity> WithTicket(const omc_identity& from, std::span<const u8> ticket)
{
  return Copy(from, false, ticket);
}

std::shared_ptr<const omc_identity> FromPlayerSeat(std::string_view answer, const omc_key& session)
{
  const std::optional<picojson::object> object = Parse(answer);
  if (!object)
    return nullptr;
  omc_identity me{};
  me.session = session;
  const Common::ScopeGuard wipe([&] { mbedtls_platform_zeroize(&me.session, sizeof(me.session)); });
  omc_seat& seat = me.seats[0];
  if (!Unhex(Text(*object, "player"), seat.player, sizeof seat.player) ||
      !Unhex(Text(*object, "delegation"), seat.delegation, sizeof seat.delegation))
  {
    return nullptr;
  }
  const auto not_after = object->find("notAfter");
  if (not_after != object->end() && not_after->second.is<double>())
    seat.not_after = static_cast<u64>(std::max(0.0, not_after->second.get<double>()));
  const std::string hex = Text(*object, "voucher");
  std::vector<u8> voucher(hex.size() / 2);
  if (!voucher.empty() && Unhex(hex, voucher.data(), voucher.size()))
  {
    seat.voucher[0] = voucher.data();
    seat.voucher_len[0] = voucher.size();
    seat.n_vouchers = 1;
  }
  me.n_seats = 1;
  // A new nonce here too: the seat is the player's, the identity this match's.
  return Copy(me, true);
}

std::shared_ptr<const omc_identity> FromPlayerSeats(std::string_view answer, const omc_key& session,
                                                    size_t count)
{
  const auto object = Parse(answer);
  if (!object || !count || count > OMC_MAX_PORTS)
    return nullptr;
  const auto it = object->find("seats");
  if (it == object->end() && count == 1)
    return FromPlayerSeat(answer, session);
  if (it == object->end() || !it->second.is<picojson::array>() ||
      it->second.get<picojson::array>().size() != count)
    return nullptr;
  omc_identity me{};
  me.session = session;
  const Common::ScopeGuard wipe([&] { mbedtls_platform_zeroize(&me.session, sizeof(me.session)); });
  std::array<std::shared_ptr<const omc_identity>, OMC_MAX_PORTS> keep;
  for (const auto& row : it->second.get<picojson::array>())
  {
    auto& seat = keep[me.n_seats];
    seat = FromPlayerSeat(row.serialize(), session);
    if (!seat)
      return nullptr;
    me.seats[me.n_seats++] = seat->seats[0];
  }
  return Copy(me, true);
}

std::optional<omc_key> GuestKey(const std::string& file)
{
  const fs::path path = StringToPath(file);
  std::array<u8, 32> secret{};
  const std::optional<std::string> kept = ReadFile(path);
  std::string_view hex = kept ? std::string_view(*kept) : std::string_view();
  while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r'))
    hex.remove_suffix(1);
  omc_key key{};
  if (!Unhex(hex, secret.data(), secret.size()))
  {
    if (omc_key_new(&key) != 0 || !WriteFile(path, Hex(key.secret) + "\n"))
      return std::nullopt;
    return key;
  }
  omc_key_load(&key, secret.data());
  return key;
}

std::shared_ptr<const omc_identity> Handed(const char* profile, int* result)
{
  omc_identity me{};
  const int handed = omc_identity_handed(&me, profile);
  if (result)
    *result = handed;
  if (handed != 0)
    return nullptr;
  auto out = Copy(me, false);
  std::fill_n(reinterpret_cast<volatile u8*>(&me.session), sizeof me.session, u8{0});
  return out;
}

LocalPartner::~LocalPartner()
{
  Clear();
}

void LocalPartner::Clear()
{
  mbedtls_platform_zeroize(&m_key, sizeof(m_key));
  m_created = false;
}

std::shared_ptr<const omc_identity> LocalPartner::Join(const omc_identity& first, const char* profile,
                                                       u64 now)
{
  if (first.n_seats != 1 || omc_seat_check(&first.seats[0], profile, first.session.id, 0, now))
    return nullptr;
  if (!m_created)
  {
    if (omc_key_new(&m_key))
      return nullptr;
    m_created = true;
  }
  omc_identity both = first;
  const Common::ScopeGuard wipe([&] { mbedtls_platform_zeroize(&both.session, sizeof(both.session)); });
  both.seats[1] = {};
  if (std::ranges::equal(m_key.id, first.seats[0].player) ||
      omc_seat_sign(&both.seats[1], &m_key, profile, first.session.id, 1, now + SEAT_SECONDS))
    return nullptr;
  both.n_seats = 2;
  return Copy(both, false);
}

u64 FirstExpiry(const omc_identity& me)
{
  if (me.n_seats <= 0 || me.n_seats > OMC_MAX_PORTS)
    return 0;
  u64 expiry = me.seats[0].not_after;
  for (int i = 1; i < me.n_seats; ++i)
    expiry = std::min<u64>(expiry, me.seats[i].not_after);
  return expiry;
}

std::shared_ptr<const omc_identity> Guest(const omc_key& player, const char* profile, u64 now)
{
  omc_identity me{};
  if (omc_identity_new(&me, nullptr) != 0 ||
      omc_seat_sign(&me.seats[0], &player, profile, me.session.id, 0, now + SEAT_SECONDS) != 0)
  {
    return nullptr;
  }
  me.n_seats = 1;
  return Copy(me, false);
}

Seats Check(const omc_identity* them, const char* profile, u64 now)
{
  if (!them || them->n_seats <= 0)
    return Seats::None;
  for (int i = 0; i < std::min(them->n_seats, OMC_MAX_PORTS); ++i)
  {
    if (omc_seat_check(&them->seats[i], profile, them->session.id, static_cast<u8>(i), now) != 0)
      return Seats::Wrong;
  }
  return Seats::Good;
}

}  // namespace Omc::Signing
