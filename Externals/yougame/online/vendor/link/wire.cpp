#include "wire.hpp"

#include <cstring>
#include <vector>

#include <monocypher.h>

namespace yglink {
bool random_bytes(void* out, size_t size);  // random.cpp

namespace {
void nonce_for(uint64_t counter, uint8_t nonce[12]) {
  std::memset(nonce, 0, 12);
  put64(nonce + 4, counter);
}
bool known(uint8_t kind) { return kind >= 1 && kind <= 5; }
}  // namespace

size_t seal(const Key& key, const Header& header, const uint8_t* payload, size_t size, uint8_t* out) {
  if (header.counter == 0 || size > MAX_GAME_DATAGRAM || !known(uint8_t(header.kind))) return 0;
  out[0] = WIRE_MAGIC;
  out[1] = uint8_t(header.kind);
  put16(out + 2, header.seat);
  put64(out + 4, header.counter);
  uint8_t nonce[12];
  nonce_for(header.counter, nonce);
  crypto_aead_ctx ctx;
  // One message per context: RFC 8439 ChaCha20-Poly1305 (Monocypher rekeys a context after each
  // write, so it is never reused).
  crypto_aead_init_ietf(&ctx, key.data(), nonce);
  crypto_aead_write(&ctx, out + WIRE_HEADER, out + WIRE_HEADER + size, out, WIRE_HEADER, payload, size);
  crypto_wipe(&ctx, sizeof ctx);
  return size + WIRE_OVERHEAD;
}

bool peek(const uint8_t* data, size_t size, Header* header) {
  if (size < WIRE_OVERHEAD || size > MAX_SEALED || data[0] != WIRE_MAGIC || !known(data[1])) return false;
  header->kind = Kind(data[1]);
  header->seat = get16(data + 2);
  header->counter = get64(data + 4);
  return header->counter != 0;
}

long open(const Key& key, const uint8_t* data, size_t size, Header* header, uint8_t* out) {
  if (!peek(data, size, header)) return -1;
  const size_t length = size - WIRE_OVERHEAD;
  uint8_t nonce[12];
  nonce_for(header->counter, nonce);
  crypto_aead_ctx ctx;
  crypto_aead_init_ietf(&ctx, key.data(), nonce);
  const int mismatch = crypto_aead_read(&ctx, out, data + WIRE_HEADER + length, data, WIRE_HEADER,
                                        data + WIRE_HEADER, length);
  crypto_wipe(&ctx, sizeof ctx);
  return mismatch ? -1 : long(length);
}

bool ReplayWindow::fresh(uint64_t counter) const {
  if (counter == 0) return false;
  if (counter > top) return true;
  const uint64_t age = top - counter;
  return age < 64 && !((seen >> age) & 1);
}

void ReplayWindow::take(uint64_t counter) {
  if (counter > top) {
    const uint64_t shift = counter - top;
    seen = shift >= 64 ? 0 : seen << shift;
    seen |= 1;
    top = counter;
  } else if (top - counter < 64) {
    seen |= uint64_t{1} << (top - counter);
  }
}

bool generate_keypair(KeyPair* pair) {
  if (!random_bytes(pair->secret.data(), pair->secret.size())) return false;
  crypto_x25519_public_key(pair->pub.data(), pair->secret.data());
  return true;
}

namespace {
bool field(std::vector<uint8_t>& out, const uint8_t* data, size_t size) {
  if (size > 256) return false;
  for (int i = 3; i >= 0; --i) out.push_back(uint8_t(size >> (8 * i)));
  out.insert(out.end(), data, data + size);
  return true;
}
bool field(std::vector<uint8_t>& out, const std::string& s) {
  return field(out, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
}  // namespace

bool derive_keys(const std::array<uint8_t, 32>& secret, const PublicKey& localPub,
                 const PublicKey& remotePub, bool low, const Binding& b, Key* send, Key* receive) {
  uint8_t shared[32];
  crypto_x25519(shared, secret.data(), remotePub.data());
  static const uint8_t zero[32] = {};
  if (!crypto_verify32(shared, zero)) {
    crypto_wipe(shared, sizeof shared);
    return false;
  }
  const PublicKey& lowPub = low ? localPub : remotePub;
  const PublicKey& highPub = low ? remotePub : localPub;
  std::vector<uint8_t> context;
  const std::string label = "yg.direct v1";
  bool ok = field(context, label) && field(context, b.room) && field(context, b.game) &&
            field(context, b.match) && field(context, low ? b.localId : b.peerId) &&
            field(context, lowPub.data(), lowPub.size()) &&
            field(context, low ? b.localGeneration : b.peerGeneration) &&
            field(context, low ? b.peerId : b.localId) &&
            field(context, highPub.data(), highPub.size()) &&
            field(context, low ? b.peerGeneration : b.localGeneration);
  if (ok) {
    const size_t base = context.size();
    Key loHi{}, hiLo{};
    for (const auto& [name, key] : {std::pair<const char*, Key*>{"lo-hi", &loHi}, {"hi-lo", &hiLo}}) {
      context.resize(base);
      field(context, std::string(name));
      crypto_blake2b_keyed(key->data(), key->size(), shared, sizeof shared, context.data(), context.size());
    }
    *send = low ? loHi : hiLo;
    *receive = low ? hiLo : loHi;
    crypto_wipe(loHi.data(), loHi.size());
    crypto_wipe(hiLo.data(), hiLo.size());
  }
  crypto_wipe(shared, sizeof shared);
  return ok;
}

namespace {
const char ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
int value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '-') return 62;
  if (c == '_') return 63;
  return -1;
}
}  // namespace

std::string base64url(const uint8_t* data, size_t size) {
  std::string out;
  uint32_t acc = 0;
  int bits = 0;
  for (size_t i = 0; i < size; ++i) {
    acc = acc << 8 | data[i];
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      out += ALPHABET[(acc >> bits) & 63];
    }
  }
  if (bits > 0) out += ALPHABET[(acc << (6 - bits)) & 63];
  return out;
}

bool from_base64url(std::string_view text, uint8_t* out, size_t size) {
  if (text.size() != (size * 8 + 5) / 6) return false;
  uint32_t acc = 0;
  int bits = 0;
  size_t n = 0;
  for (char c : text) {
    const int v = value(c);
    if (v < 0) return false;
    acc = acc << 6 | uint32_t(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n == size) return false;
      out[n++] = uint8_t(acc >> bits);
    }
  }
  // The leftover bits must be zero (one canonical spelling per key).
  return n == size && (acc & ((1u << bits) - 1)) == 0;
}

void wipe(void* data, size_t size) { crypto_wipe(data, size); }
}  // namespace yglink
