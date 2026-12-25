// The signed bytes of YouGame's open matchmaker queue (web app/api/omc/queue/route.ts, lib/omc-queue.ts): a guest Find
// queues there with no YouGame account. The session key signs the request and the queue socket's upgrade; the player
// key signs the delegation. Nothing here keeps or logs a key or a signature.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "monocypher-ed25519.h"

namespace ygonline {
// SHA-256 (FIPS 180-4), raw 32 bytes.
inline std::string omcSha256(const std::string& m) {
  static const uint32_t K[64]={0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,
    0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,
    0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,
    0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
  uint32_t h[8]={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
  std::string b=m; b+='\x80'; while (b.size()%64!=56) b+=char(0);
  const uint64_t bits=uint64_t(m.size())*8; for (int i=7;i>=0;i--) b+=char(bits>>(i*8));
  const auto r=[](uint32_t x,int n){ return (x>>n)|(x<<(32-n)); };
  for (size_t at=0;at<b.size();at+=64) {
    uint32_t w[64];
    for (int i=0;i<16;i++) w[i]=uint32_t(uint8_t(b[at+i*4]))<<24|uint32_t(uint8_t(b[at+i*4+1]))<<16|uint32_t(uint8_t(b[at+i*4+2]))<<8|uint8_t(b[at+i*4+3]);
    for (int i=16;i<64;i++) w[i]=w[i-16]+(r(w[i-15],7)^r(w[i-15],18)^(w[i-15]>>3))+w[i-7]+(r(w[i-2],17)^r(w[i-2],19)^(w[i-2]>>10));
    uint32_t a=h[0],bb=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
    for (int i=0;i<64;i++) {
      const uint32_t t1=hh+(r(e,6)^r(e,11)^r(e,25))+((e&f)^(~e&g))+K[i]+w[i], t2=(r(a,2)^r(a,13)^r(a,22))+((a&bb)^(a&c)^(bb&c));
      hh=g; g=f; f=e; e=d+t1; d=c; c=bb; bb=a; a=t1+t2;
    }
    h[0]+=a; h[1]+=bb; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
  }
  crypto_wipe(b.data(),b.size());
  std::string out; for (auto x:h) for (int i=3;i>=0;i--) out+=char(x>>(i*8));
  return out;
}
// Standard base64 with padding (the queue's keys and signatures), or base64url without (nonces).
inline std::string omcBase64(const std::string& bytes, bool url = false) {
  const char* a = url ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                      : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  uint32_t acc = 0;
  int have = 0;
  for (const unsigned char c : bytes) {
    acc = acc << 8 | c;
    have += 8;
    while (have >= 6) out += a[acc >> (have -= 6) & 63];
  }
  if (have) out += a[acc << (6 - have) & 63];
  if (!url) while (out.size() % 4) out += '=';
  return out;
}
// What the player key signs (crossplay IDENTITY.md "Keys"): "omc deleg1" ‖ profile ‖ session key ‖ seat u8 ‖ not after
// u64 big-endian.
inline std::string omcDelegationBytes(const std::string& profile, const std::string& session32, uint8_t seat, uint64_t notAfter) {
  std::string m = "omc deleg1" + profile + session32;
  m += char(seat);
  for (int i = 7; i >= 0; --i) m += char(notAfter >> (i * 8));
  return m;
}
// What the session key signs for a queue request, or a queue socket's upgrade (an empty body):
// "omc queue1" ‖ url ‖ 0 ‖ time ‖ 0 ‖ nonce ‖ 0 ‖ SHA-256(body). `url` exactly as sent or answered, byte for byte.
inline std::string omcQueueBytes(const std::string& url, const std::string& time, const std::string& nonce, const std::string& body) {
  std::string m = "omc queue1" + url;
  m += '\0'; m += time; m += '\0'; m += nonce; m += '\0';
  return m + omcSha256(body);
}
using OmcHeaders = std::vector<std::pair<std::string, std::string>>;  // platform.hpp Headers
// A guest search's session key: its seed (32 bytes), wiped when the last holder lets go.
class OmcSession {
public:
  explicit OmcSession(const std::string& seed32) {
    if (seed32.size() != 32) return;
    uint8_t seed[32];
    std::memcpy(seed, seed32.data(), 32);
    crypto_ed25519_key_pair(secret_, public_, seed);  // wipes seed
    ok_ = true;
  }
  ~OmcSession() { crypto_wipe(secret_, sizeof secret_); }
  OmcSession(const OmcSession&) = delete;
  OmcSession& operator=(const OmcSession&) = delete;
  bool ok() const { return ok_; }
  std::string publicKey() const { return std::string(reinterpret_cast<const char*>(public_), 32); }
  std::string sign(const std::string& message) const {
    uint8_t s[64];
    crypto_ed25519_sign(s, secret_, reinterpret_cast<const uint8_t*>(message.data()), message.size());
    return std::string(reinterpret_cast<const char*>(s), 64);
  }
  // The four headers for `url` and `body` at `time` (Unix seconds) with `nonce` (16 to 64 of A-Z a-z 0-9 + / = _ -).
  OmcHeaders headers(const std::string& url, const std::string& body, int64_t time, const std::string& nonce) const {
    const std::string t = std::to_string(time);
    return {{"omc-time", t}, {"omc-nonce", nonce}, {"omc-session", omcBase64(publicKey())},
            {"omc-sig", omcBase64(sign(omcQueueBytes(url, t, nonce, body)))}};
  }

private:
  uint8_t secret_[64]{}, public_[32]{};
  bool ok_ = false;
};
}  // namespace ygonline
