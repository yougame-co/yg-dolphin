// Sealed datagrams between two yougame-links helpers, the replay window, and the per-link X25519
// key exchange (docs/NATIVE_NET_DIRECT.md, "Wire format" and review finding #9: link keys exist only
// in the helpers; the app sees public keys and the binding context, never a secret).
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace yglink {
constexpr size_t MAX_GAME_DATAGRAM = 1200;
constexpr size_t WIRE_HEADER = 12;
constexpr size_t WIRE_TAG = 16;
constexpr size_t WIRE_OVERHEAD = WIRE_HEADER + WIRE_TAG;             // 28
constexpr size_t MAX_SEALED = MAX_GAME_DATAGRAM + WIRE_OVERHEAD;     // 1228
constexpr uint8_t WIRE_MAGIC = 0xD7;  // never a STUN (0x00/0x01) or ChannelData (0x40-0x7F) start

// Byte 1 of a sealed datagram.
enum class Kind : uint8_t { Data = 1, Confirm = 2, Ping = 3, Pong = 4, Bye = 5 };
// A bye's one sealed payload byte: why the sender closed. Any other value (or none, from older
// helpers) reads as BYE_LEFT.
constexpr uint8_t BYE_LEFT = 0, BYE_ROOM_CLOSED = 1;

using Key = std::array<uint8_t, 32>;
using PublicKey = std::array<uint8_t, 32>;

// Layout (big-endian): magic, kind, sender's seat (u16), counter (u64), ciphertext, 16 B tag. The
// 12 header bytes are the associated data; the nonce is 4 zero bytes then the counter. Each
// direction of each link has its own key and a counter that only grows, so no nonce repeats.
struct Header {
  Kind kind = Kind::Data;
  uint16_t seat = 0;
  uint64_t counter = 0;
};

// Seals `size` bytes (at most MAX_GAME_DATAGRAM) into `out` (size + WIRE_OVERHEAD bytes). Returns
// the sealed size, or 0 for a counter of 0, an unknown kind or an oversize payload.
size_t seal(const Key& key, const Header& header, const uint8_t* payload, size_t size, uint8_t* out);
// Reads the header without authenticating it: false when `data` cannot be a sealed datagram.
bool peek(const uint8_t* data, size_t size, Header* header);
// Authenticates and decrypts into `out` (at least size - WIRE_OVERHEAD bytes). Returns the payload
// size, or -1 when the datagram is not authentic. Nothing is written to `out` on failure.
long open(const Key& key, const uint8_t* data, size_t size, Header* header, uint8_t* out);

// The newest counter received and the 63 before it. Anything older, or already seen, is a replay.
struct ReplayWindow {
  uint64_t top = 0;
  uint64_t seen = 0;  // bit i: counter top - i was taken
  bool fresh(uint64_t counter) const;
  void take(uint64_t counter);
};

// A fresh X25519 key pair (one per link, never reused). False when the OS gives no randomness.
struct KeyPair {
  std::array<uint8_t, 32> secret{};
  PublicKey pub{};
};
bool generate_keypair(KeyPair* pair);

// What both apps bind into a link's keys (P1 supplies it; the helper adds both public keys).
struct Binding {
  std::string room, game, match, localId, peerId, localGeneration, peerGeneration;
};
// K(direction) = BLAKE2b-256 keyed with X25519(secret, remote), over a length-delimited context:
//   "yg.direct v1", room, game, match, low id, low public key, low generation, high id, high
//   public key, high generation, direction ("lo-hi" for what the low side sends).
// `low` says whether this side is the low (controlling) one. False for an all-zero shared secret
// (a low-order public key) or a field over 256 bytes.
bool derive_keys(const std::array<uint8_t, 32>& secret, const PublicKey& localPub,
                 const PublicKey& remotePub, bool low, const Binding& binding, Key* send,
                 Key* receive);

std::string base64url(const uint8_t* data, size_t size);
// Strict unpadded base64url of exactly `size` bytes.
bool from_base64url(std::string_view text, uint8_t* out, size_t size);
void wipe(void* data, size_t size);

inline void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline uint16_t get16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline void put64(uint8_t* p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = uint8_t(v >> (56 - 8 * i)); }
inline uint64_t get64(const uint8_t* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v = v << 8 | p[i];
  return v;
}
}  // namespace yglink
