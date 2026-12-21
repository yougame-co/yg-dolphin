// Match flow ported, without Qt, from YouGame's own Dolphin plugin code (YouGameMatch/QueueRules).
#include "match.hpp"
#include "agent_test.hpp"
#include "monocypher-ed25519.h"
#include "omc/room_relay.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

namespace ygonline {
namespace {
using V = json::Value;
std::string str(const V& v, const char* k) { return v.str(k).value_or(""); }
V parse(const std::string& s) { auto v = json::parseLoose(s); return v ? std::move(*v) : V{}; }
void wipe(std::string& s) { crypto_wipe(s.data(),s.size()); s.clear(); }
std::string unhex(const std::string& s) {
  if (s.size()%2 || s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) return {};
  std::string out; out.reserve(s.size()/2);
  for (size_t i=0;i<s.size();i+=2) {
    const auto d=[](char c){ return c<='9'? c-'0' : (c|32)-'a'+10; };
    out += char(d(s[i])*16+d(s[i+1]));
  }
  return out;
}
// SHA-256 (FIPS 180-4), for join codes and the replay journal.
std::string sha256(const std::string& m, const ReplayExpired& expired = {}) {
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
    if (expired && at % 65536 == 0 && expired()) return {};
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
bool proposal(const std::string& p) { return p.size()==32 && p.find_first_not_of("0123456789abcdef")==std::string::npos; }
std::string words(const V& a) {
  const auto code = str(a,"code");
  if (code=="search_replaced" || code=="replaced") return "You're searching from another window.";
  if (code=="unreachable") return "Couldn't reach YouGame. Check your connection.";
  const auto error = str(a,"error");
  // A request this app or page doesn't know yet (a newer library on an older app) is never shown as is: the box read
  // "YouGame: Unknown request". Match::refusal logs which request it was.
  if (error.rfind("Unknown request",0)==0) return "This YouGame version can't do that yet. Update YouGame and try again.";
  return error.empty()? "Couldn't go online. Try again." : error;
}
std::string clean(std::string s) { // NAME=value lines cannot carry embedded line breaks or NULs.
  for (auto& c:s) if (c=='\n' || c=='\r' || c=='\0') c=' ';
  return s;
}
// A go frame's (or ticket result's) `equiv: {group, tags}` as OMC_EQUIV's comma list, or "" unless
// it is exactly what libomc accepts: 2..24 lower-case 64-hex tags, strictly ascending, group the first,
// our own fingerprint among them.
// libomc refuses the whole ticket on a bad OMC_ line, so anything else sends nothing.
std::string lower(std::string s) { for (auto& c:s) if (c>='A'&&c<='F') c=char(c-'A'+'a'); return s; }
std::string equivTags(const json::Value* e,const std::string& mine) {
  if (!e || e->type!=json::Value::Type::Object || mine.size()!=64) return "";
  const auto* tags=e->get("tags");
  if (!tags || tags->type!=json::Value::Type::Array || tags->array.size()<2 || tags->array.size()>24) return "";
  std::string out, last;
  for (const auto& t:tags->array) {
    if (t.type!=json::Value::Type::String || t.string.size()!=64) return "";
    for (const char c:t.string) if (!((c>='0'&&c<='9')||(c>='a'&&c<='f'))) return "";
    if (!last.empty() && t.string<=last) return "";
    if (!out.empty()) out+=',';
    out+=t.string; last=t.string;
  }
  if (e->str("group")!=tags->array.front().string) return ""; // present, and the smallest tag
  return out.find(mine)==std::string::npos?"":out;          // our own build is one of them
}
std::string capped(std::string s,size_t n) { // the site's words, kept to whole UTF-8 characters
  if (s.size()<=n) return s;
  while (n && (static_cast<unsigned char>(s[n])&0xC0)==0x80) --n;
  s.resize(n); return s;
}
}
std::string matchHex(const std::string& bytes) {
  const char* h="0123456789abcdef";
  std::string out; out.reserve(bytes.size()*2);
  for (unsigned char c:bytes) { out+=h[c>>4]; out+=h[c&15]; }
  return out;
}
std::string sha256Hex(const std::string& bytes, const ReplayExpired& expired) { return matchHex(sha256(bytes, expired)); }
// An omc join code (omc src/udp.c): base32 of secret[10], ip[4] port[2] per address, then
// sha256(all before)[0]. Older copies in the same pools send and read these, so the room's
// "code" is one too; the address is 0.0.0.0:0 because the match link carries the packets.
static const char CODE_DIGITS[]="0123456789ABCDEFGHJKMNPQRSTVWXYZ";
std::string matchJoinCode(const std::string& secret) {
  if (secret.size()!=10) return {};
  std::string b; b.reserve(17); b+=secret; b.append(6,'\0'); auto h=sha256(b); b+=h[0]; wipe(h);
  std::string out; uint32_t acc=0; int have=0;
  for (unsigned char c:b) { acc=acc<<8|c; have+=8; while (have>=5) { have-=5; out+=CODE_DIGITS[acc>>have&31]; } }
  if (have) out+=CODE_DIGITS[acc<<(5-have)&31];
  wipe(b); acc=0;
  return out;
}
std::string matchCodeSecret(const std::string& code) {
  std::string b; b.reserve(10+4*6+1); uint32_t acc=0; int have=0;
  for (char c:code) {
    if (c>='a' && c<='z') c=char(c-32);
    if (c==' ' || c=='-' || c=='\n' || c=='\r') continue;
    if (c=='O') c='0';
    if (c=='I' || c=='L') c='1';
    const char* at=c?std::strchr(CODE_DIGITS,c):nullptr;
    if (!at) { wipe(b); return {}; }
    acc=acc<<5|uint32_t(at-CODE_DIGITS); have+=5;
    if (have>=8) { if (b.size()==10+4*6+1) { wipe(b); return {}; } have-=8; b+=char(acc>>have); }
  }
  acc=0;
  if (b.size()<10+7 || (b.size()-11)%6) { wipe(b); return {}; }
  auto body=b.substr(0,b.size()-1); auto h=sha256(body); wipe(body);
  const bool ok=h[0]==b.back(); wipe(h);
  std::string secret=ok?b.substr(0,10):std::string(); wipe(b);
  return secret;
}
namespace {
namespace fs = std::filesystem;
// The Ed25519 public key (lower-case hex) of a 32-byte session seed; the secret half is wiped here.
std::string publicKey(const std::string& seed32) {
  uint8_t seed[32], secret[64], pub[32];
  std::memcpy(seed,seed32.data(),32); crypto_ed25519_key_pair(secret,pub,seed);
  crypto_wipe(seed,sizeof seed); crypto_wipe(secret,sizeof secret);
  return matchHex(std::string(reinterpret_cast<char*>(pub),32));
}
// UTF-8 paths on every OS; u8path is deprecated from C++20 on.
fs::path utf8Path(const std::string& s) {
#if __cplusplus >= 202002L || (defined(_MSVC_LANG) && _MSVC_LANG >= 202002L)
  return fs::path(std::u8string(s.begin(),s.end()));
#else
  return fs::u8path(s);
#endif
}
std::string utf8(const fs::path& p) {
  const auto u=p.u8string(); return std::string(u.begin(),u.end());
}
} // namespace
std::vector<std::string> Platform::listFiles(const std::string& dir,const std::string& suffix) {
  std::vector<std::string> out; std::error_code e;
  for (fs::directory_iterator it(utf8Path(dir),e),end; !e && it!=end; it.increment(e)) {
    const auto name=utf8(it->path().filename());
    if (name.size()>suffix.size() && name.compare(name.size()-suffix.size(),suffix.size(),suffix)==0 && it->is_regular_file(e))
      out.push_back(utf8(it->path()));
  }
  std::sort(out.begin(),out.end());
  return out;
}
std::string Platform::readFile(const std::string& path,size_t max) {
  std::error_code e; const auto n=fs::file_size(utf8Path(path),e);
  if (e || n==0 || n>max) return {};
  std::ifstream f(utf8Path(path),std::ios::binary); if (!f) return {};
  std::string out(size_t(n),'\0');
  if (!f.read(out.data(),std::streamsize(n)) || f.peek()!=std::char_traits<char>::eof()) return {};
  return out;
}
bool Platform::removeFile(const std::string& path) { std::error_code e; return fs::remove(utf8Path(path),e); }
MatchConfig MatchConfig::read(const std::string& bytes, MatchConfig c) {
  const auto v=parse(bytes);
  const auto field=[&](const char* k,std::string& out){ if (auto s=v.str(k)) out=*s; };
  field("slug",c.slug); field("version",c.version); field("pool",c.pool); field("omc_pool",c.pool);
  field("omc_fingerprint",c.fingerprint); field("profile",c.profile); field("omc_profile",c.profile);
  field("omc_data_dir",c.dataDir); field("copy_build",c.copyBuild);
  if (auto b=v.flag("staging")) c.staging=*b;
  if (auto b=v.flag("guest")) c.guest=*b;
  // Zero marks a present but invalid count. Only an absent field takes its default.
  const auto count=[](const V& obj,const char* key,int fallback) {
    return obj.get(key)?int(obj.integer(key,1,8).value_or(0)):fallback;
  };
  c.seats=count(v,"seats",c.seats);
  if (const auto* m=v.get("modes"); m && c.modes.empty()) {
    for (const auto& e:m->array) {
      const int players=count(e,"players",0);
      c.modes.push_back({str(e,"id"),str(e,"pool"),players,count(e,"minPlayers",players),
                         count(e,"seatsPerComputer",-1)});
    }
  }
  const auto requested=v.str("mode");
  const auto id=requested.value_or("unranked");
  if (c.modes.empty()) {
    constexpr int legacyPlayers=2;
    c.selected={id,"",legacyPlayers,legacyPlayers,c.seats};
  } else {
    auto it=std::find_if(c.modes.begin(),c.modes.end(),[&](const Mode& m){return m.id==id;});
    if (it==c.modes.end() && !requested) it=c.modes.begin();
    if (it==c.modes.end() || it->id.empty()) c.selected={id,"",0,0,0};
    else c.selected=*it;
    if (c.selected.seatsPerComputer==-1) c.selected.seatsPerComputer=c.seats;
  }
  auto& mode=c.selected;
  if (v.str("pool") || v.str("omc_pool") || mode.pool.empty()) mode.pool=c.pool;
  const int total=count(v,"players",mode.players);
  mode.players=total<=mode.players?total:0;
  return c;
}
bool MatchConfig::validCounts() const {
  const auto& m=selected;
  return m.players>=2 && m.players<=8 && m.minPlayers>=1 && m.minPlayers<=m.players &&
         seats>=1 && seats<=m.seatsPerComputer && m.seatsPerComputer<=m.players;
}
std::string MatchConfig::roomTarget(const V& invite) const {
  Object target; target.str("room",str(invite,"room"));
  // The app's join push names the invited mode. Never import arbitrary Find options from a push.
  if (!modes.empty()) if (auto id=invite.str("inviteMode")) target.str("mode",*id);
  return target.text();
}
namespace {
// The room relay's omc_link as a MatchChannel: the match's packets over the room's socket. done() when the last
// holder (the driver's give(), or Match) lets go.
class RelayChannel final : public MatchChannel {
public:
  explicit RelayChannel(const omc_link& l) : link_(l) {}
  ~RelayChannel() override { if (link_.done) link_.done(link_.ctx); }
  State state(uint16_t) const override { return Up; }
  void send(uint16_t, const void* p, size_t n) override { link_.send(link_.ctx, static_cast<const uint8_t*>(p), n); }
  size_t read(uint16_t, uint8_t* p, uint32_t us) override { return link_.read(link_.ctx, p, us); }
private:
  omc_link link_;
};
}
struct Match::Link {
  std::shared_ptr<MatchChannel> channel;
  uint16_t id = 0;
  bool local = false;
  bool silent = false; // OMC_TEST_DROP_PEER=2: drain incoming packets, preserving read timeouts
  bool relay = false; // over the room (no app link to close)
  std::atomic<bool> finished{false};
  MatchLinkCalls give() {
    // The driver owns this reference independently of Match/Session until done exactly once.
    auto* held=new std::shared_ptr<Link>(self.lock());
    MatchLinkCalls c;
    c.ctx=held;
    c.send=[](void* ctx,const void* p,size_t n){
      auto& l=**static_cast<std::shared_ptr<Link>*>(ctx);
      if (!l.silent) l.channel->send(l.id,p,n);
    };
    c.read=[](void* ctx,uint8_t* p,uint32_t us){
      auto& l=**static_cast<std::shared_ptr<Link>*>(ctx);
      const auto n=l.channel->read(l.id,p,us);
      return l.silent?size_t(0):n;
    };
    c.done=[](void* ctx){ auto* l=static_cast<std::shared_ptr<Link>*>(ctx); (*l)->finished=true; delete l; };
    return c;
  }
  std::weak_ptr<Link> self;
};
Match::Match(Loop& l, Platform& p, MatchConfig c, Send s, Channel open)
    :loop_(l),platform_(p),config_(std::move(c)),active_(config_),write_(std::move(s)),channelOpen_(std::move(open)) {
  // Every omc_rr_* call is on this loop; it calls back only from inside them. No wake: tick pumps every 10 ms.
  omc_room_host h{};
  h.ctx=this;
  h.send_frame=[](void* ctx,const char* f,size_t n){
    auto* m=static_cast<Match*>(ctx); if (!m->conn_) return -1;
    m->send(m->conn_,std::string(f,n)); return 0;
  };
  h.log=[](void* ctx,const char* line){ static_cast<Match*>(ctx)->platform_.log(line); };
  rr_=omc_rr_new(&h);
}
Match::~Match() { omc_rr_free(rr_); wipe(request_); wipe(findSeed_); wipe(sessionSeed_); wipe(identity_); wipe(secret_); wipe(output_); }
void Match::resetSnapshot() {
  std::lock_guard lock(snapshot_); failed_=false; wipe(output_); handed_=true; taken_=false; opponent_.clear();
}
void Match::show(const std::string& phase,const std::string& text,const std::string& error) {
  const std::string shown=phase=="queue" && !accepted_.empty()?"proposed":phase;
  auto o=Object().str("phase",shown).str("text",text);
  if (!error.empty()) o.str("error",error);
  if (preparingAt_) o.flag("preparing",true);  // a friend in the room is still getting the build
  std::lock_guard lock(snapshot_);
  // Same phase, text and error as what next() last had to report: not a new event.
  if (o.text()==status_ && phase==phase_ && text==text_ && failed_==!error.empty()) return;
  phase_=phase; shownPhase_=shown; status_=o.text(); failed_=!error.empty(); text_=text; ++shown_;
}
void Match::ask(const std::string& type,const std::string& body,std::function<void(const V&)> done,int64_t timeout,bool local) {
  const auto id=++next_;
  const auto value=parse(body);
  Object o; o.num("id",id).str("type",type);
  for (const auto& [k,v]:value.object) if (k!="id" && k!="type") o.raw(k,dump(v));
  const bool receipt=type=="matchReceipt";
  const bool own=(type=="directClose" || type=="netClose")?local:guest() || receipt;
  // A file upload's reply still deletes the file after the match ends.
  pending_.emplace(id,Pending{type,loop_.now()+timeout,generation_,std::move(done),receipt,own});
  if (!(own && localSend?localSend:write_)("yg "+o.text()+"\n")) {
    // Same delivery discipline as real replies; never recursively fail a half-built request.
    pending_[id].until=loop_.now();
  }
}
namespace { constexpr const char* NO_SLUG="This game hasn't set its YouGame slug."; }
void Match::find(const std::string& mode,const std::string& target) {
  find(mode,target,MatchConfig::read(target,config_));
}
// Use the same resolved settings as the host, including the launching app's staging choice.
void Match::find(const std::string& mode,const std::string& target,MatchConfig active) {
  const auto selectedRoom=str(parse(target),"room");
  if (mode=="room" && !selectedRoom.empty() && selectedRoom==friendRoom_) return;
  cancel();
  if (mode!="queue" && mode!="friend" && mode!="room" && mode!="invite") {
    // A game's own mistake, not a player's: say which call, so it shows in the game's first test.
    platform_.log("YouGame: find(\""+mode.substr(0,32)+"\") is not a match mode; use queue, friend, room or invite.");
    return fail("Choose queue, friend, room or invite.");
  }
  if (!target.empty()) { auto v=json::parse(target); if (!v || v->type!=V::Type::Object) return fail("Couldn't read the match options."); }
  if (!active.validCounts()) return fail("Couldn't read the match options.");
  mode_=mode; target_=target; active_=std::move(active);
  if (mode!="queue") active_.guest=false;  // guest mode is a queue search's only
  // An empty slug isn't a failure yet: inside the app the hello answer names the game (the app knows which listing it
  // started), so a build the app runs needs no slug of its own. hello() fails with this message when nothing names it.
  if (active_.agentTest && !active_.staging) return fail("This test seat plays on staging only.");
  const auto t=parse(target);
  auto name=str(t,"name");
  const auto first=name.find_first_not_of(" \t\r\n");
  name=first==std::string::npos?"":name.substr(first,name.find_last_not_of(" \t\r\n")-first+1);
  if (mode=="friend" && name.empty()) return fail("Enter your friend's YouGame name or player code.");
  if (mode=="room" && str(t,"room").empty()) return fail("Choose the room to join.");
  searchText_= mode=="friend"? "Waiting for "+name+"..." : mode=="invite"? "Pick a friend in YouGame..." : mode=="room"? "Waiting for your friend..." : "Looking for an opponent...";
  const auto& selected=active_.selected;
  Object lobby; lobby.num("version",1).num("minPlayers",selected.minPlayers).num("maxLocalPlayers",selected.seatsPerComputer);
  // A manifest that declares its pools per mode (modes[].pool) queues in that mode's pool with no extra line.
  if (!selected.pool.empty()) lobby.str("compatibility",selected.pool);
  Object req; req.num("players",selected.players).str("mode",selected.id).flag("ranked",t.flag("ranked").value_or(false)).raw("lobby",lobby.text());
  // The site looks this copy's replay-equivalence group up by its omc name tag when the build posted no playback
  // result of its own (another build's result naming this tag puts both in one group). Only a well-formed tag is sent.
  if (unhex(active_.fingerprint).size()==32) req.str("omc_fingerprint",lower(active_.fingerprint));
  // The name and version the game's omc HELLO gives ("Brawl Online v0.2.15"), for the pool's build-pair record only.
  if (!active_.copyBuild.empty() && active_.copyBuild.size()<=256) req.str("copy_build",active_.copyBuild);
  // The game's own matchmaker, when it pairs its own copies itself (crossplay MATCHMAKER-PROTOCOL.md own_mm): the pool
  // never pairs two seats with the same one. Only 1-32 of a-z 0-9 - goes on.
  if (const auto om=str(t,"own_mm"); !om.empty() && om.size()<=32 && om.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")==std::string::npos) req.str("own_mm",om);
  if (mode=="friend") req.str("direct",name);
  if (mode=="room") { friendRoom_=str(t,"room"); req.str("room",friendRoom_); }
  if (guest()) {
    // A guest search (POST /api/omc/queue, Host omcQueue): its pool by the game's profile and fingerprint, no account.
    if (unhex(active_.fingerprint).size()!=32) return fail("This game's guest search needs its omc_fingerprint.");
    req.str("profile",active_.profile.empty()? active_.slug+"@0":active_.profile);
    if (!selected.pool.empty()) req.str("name",selected.pool);
    if (const auto ch=str(t,"channel"); !ch.empty()) req.str("channel",ch);
  }
  wipe(request_); request_=req.text(); requestType_=guest()? "omcQueue":"mpTicket";
  // An agent's test copy names the pool its search is tagged with (the user agent carries it, agent_test.hpp), so a
  // run's log shows which seats it can meet. Real players have no test label: nothing is logged for them.
  if (const char* label=std::getenv("YOUGAME_TEST_LABEL"); label && *label) {
    const std::string ua=onlineUserAgent(label,std::getenv("YOUGAME_TEST_POOL")), mark=" YouGameTestPool/";
    const auto at=ua.find(mark);
    platform_.log("YouGame online: test search ("+mode+"), "+requestType_+", pool "+(at==std::string::npos? std::string("none") : ua.substr(at+mark.size())));
  }
  if (mode=="queue") findKey();
  finding_=true; helloTries_=0; helloAt_=0;
  show("queue",searchText_);
  hello();
}
void Match::hello() {
  helloAt_=loop_.now(); ++helloTries_;
  ask("hello",Object().str("game",active_.slug).str("version",active_.version).str("engine","native").num("connects",1).text(),[this](const V& a){
    const auto* r=a.get("result");
    if (a.flag("ok")!=true || !r) {
      // No app and no slug: the in-process host refuses at once ("Say which game this is."); say so now, not in 30 s.
      if (finding_ && active_.slug.empty() && str(a,"code")=="badRequest") fail(NO_SLUG);
      return;
    }
    hello_=*r; withoutApp_=r->flag("app")==false;
    if (const auto* g=r->get("game"); g && active_.slug.empty()) {
      active_.slug=g->str("slug").value_or("");
      if (active_.version.empty()) active_.version=g->str("version").value_or("");
      if (config_.slug.empty()) config_.slug=active_.slug;
      if (config_.version.empty()) config_.version=active_.version;
      // The token stays in every build linking this code, static links included: pack-platform's upload check looks for
      // it to tell a library that waits for the app's answer from one that refused before asking.
      if (!active_.slug.empty()) platform_.log("YouGame online: the app named this game (yougame_online_find_waits_for_app)");
    }
    if (finding_ && active_.slug.empty()) return fail(NO_SLUG);
    const auto* b=r->get("netBroker");
    const auto brokerMode=b? str(*b,"mode"):"";
    broker_=brokerMode=="internet" || brokerMode=="yougame";
    links_=b && b->get("direct") && b->get("direct")->type==V::Type::Object;
    if (auto* p=r->get("player")) playerName_=str(*p,"name");
    // A private client or a cached stdio hello can be the first place we see the invitation.
    if (finding_ && broker_ && !withoutApp_ && !guest() && mode_=="queue" &&
        !str(*r,"room").empty() && claimHelloRoom())
      return find("room",config_.roomTarget(*r));
    if (finding_ && broker_) begin();
  },5000);
}
void Match::begin() {
  finding_=false;
  if (mode_=="invite") {
    ask("mpFriend",Object().num("players",active_.selected.players).str("mode",active_.selected.id).text(),[this](const V& a){
      if (a.flag("ok")!=true) { if (str(a,"code")=="cancelled") return cancel(); return fail(refusal("mpFriend",a)); }
      const auto* r=a.get("result"); const auto room=r? r->str("code").value_or(str(*r,"room")):"";
      if (room.empty()) return fail("YouGame didn't name a friend's room.");
      friendRoom_=room;
      auto req=parse(request_); req.object.emplace_back("room",parse(json::quote(room))); request_=dump(req);
      requestType_="mpFriendRoom"; ticket();
    },600000);
  } else {
    // The app's page proves the invited room first.
    if (mode_=="room" && !withoutApp_) requestType_="mpFriendRoom";
    ticket();
  }
}
void Match::ticket(bool renew) {
  ask(requestType_,request_,[this,renew](const V& a){
    if (a.flag("ok")!=true && !renew) {
      if (str(a,"code")=="cancelled") return cancel();
      // Only the app's answer page for a game it did not start proves a room (mpFriendRoom); the page of a game the
      // app started answers "Unknown request", and there the room's in-app ticket is the way in (the app's own join
      // push, local-channel.ts JOIN: "join, then its in-app ticket"). So that one refusal asks mpTicket once instead.
      if (requestType_=="mpFriendRoom" && str(a,"error").rfind("Unknown request",0)==0) {
        requestType_="mpTicket"; return ticket();
      }
      // A Find with "ask_sign_in": false (a game's silent search beside its own) never opens a sign-in.
      if (str(a,"code")=="signedOut" && withoutApp_ && !signing_ && parse(target_).flag("ask_sign_in")!=false) {
        signing_=true; show("signing_in","Sign in to YouGame in your browser...");
        ask("signIn","{}",[this](const V& result){
          if (result.flag("ok")!=true) return fail(refusal("signIn",result));
          const auto* r=result.get("result"); const auto* c=r?r->get("code"):nullptr;
          const bool opened=r && r->flag("opened")==true;
          if (c) show("signing_in",std::string(opened?"Sign in to YouGame in your browser. No browser? ":"")+"Open "+str(*c,"verify_url")+" and enter the code "+str(*c,"user_code"));
        });
        return;
      }
      return fail(refusal(requestType_,a));
    }
    const auto* result=a.get("result");
    if (a.flag("ok")!=true || !result || str(*result,"ticket").empty() ||
        (renew && str(*result,"ticket")==str(ticket_,"ticket"))) {
      if (phase_=="matched") {
        platform_.log("YouGame: no fresh room ticket; trying again");
        return rejoin();
      }
      return failMatch("Couldn't get a ticket for the room.");
    }
    ticket_=*result; ticketAt_=loop_.now();
    if (renew) return connect(room_.empty()?friendRoom_:room_);
    seat();
    const bool inRoom=mode_=="friend" || !str(ticket_,"room").empty() || !friendRoom_.empty();
    if (inRoom && friendRoom_.empty()) friendRoom_=str(ticket_,"room");
    show(inRoom?"room":"queue",searchText_); roomAt_=loop_.now();
    connect("");
  },phase_=="matched"?3000:30000);
}
// A queue Find makes its match's session key before the ticket and puts the public key on it (omc_session), so the
// site can sign it into the go and link the receipt signed with it to this seat (a test build has no voucher to link
// it by). A rejoin still belongs to this seat. A new Find makes a new key.
void Match::findKey() {
  wipe(findSeed_); findSeed_=platform_.random(32);
  if (findSeed_.size()!=32) wipe(findSeed_);
  auto req=parse(request_);
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](const auto& kv){ return kv.first=="omc_session"; }),req.object.end());
  req.object.erase(std::remove_if(req.object.begin(),req.object.end(),[](const auto& kv){ return kv.first=="omc_seed"; }),req.object.end());
  if (!findSeed_.empty()) req.object.emplace_back("omc_session",parse(json::quote(publicKey(findSeed_))));
  // A guest search's request signs with the key itself (the in-process host only: guest lines never leave this process).
  if (!findSeed_.empty() && guest()) { auto h=matchHex(findSeed_); req.object.emplace_back("omc_seed",parse(json::quote(h))); wipe(h); }
  wipe(request_); request_=dump(req);
  for (auto& [k,v]:req.object) if (k=="omc_seed") wipe(v.string);
}
// TODO(crossplay row 19): the handoff still carries one playerSeat identity and voucher per machine.
void Match::seat() {
  wipe(identity_); wipe(sessionSeed_); voucher_.clear();
  // The key the Find's ticket named, for every seat this Find takes (a requeue keeps its ticket); else a fresh one.
  sessionSeed_=findSeed_.size()==32? findSeed_:platform_.random(32);
  if (sessionSeed_.size()!=32) return fail("Couldn't make the match's signing key.");
  const auto pub=publicKey(sessionSeed_);
  askingSeat_=true;
  // playerSeat's existing profile default is useful to any game; a fingerprint/pool may be a
  // compatibility label rather than an OMC profile, so don't substitute either for the profile.
  const auto profile=active_.profile.empty()? active_.slug+"@0":active_.profile;
  auto seatAsk=Object().str("profile",profile).str("session",pub);
  if (guest()) seatAsk.flag("guest",true);  // the guest key its queue request was delegated by, signed in or not
  ask("playerSeat",seatAsk.text(),[this](const V& a){
    askingSeat_=false;
    const auto* r=a.get("result");
    if (a.flag("ok")==true && r) {
      const auto p=unhex(str(*r,"player")), d=unhex(str(*r,"delegation"));
      if (p.size()==32 && d.size()==64) {
        std::string expires(8,'\0'); const auto at=uint64_t(r->integer("notAfter",0,9007199254740991LL).value_or(0));
        for (int i=0;i<8;++i) expires[i]=char(at>>(56-8*i));
        std::string raw; raw.reserve(sessionSeed_.size()+p.size()+expires.size()+d.size());
        raw+=sessionSeed_; raw+=p; raw+=expires; raw+=d;
        identity_=matchHex(raw); wipe(raw); voucher_=str(*r,"voucher");
      }
    }
    if (identity_.empty()) {
      const auto code=str(a,"code");
      platform_.log("YouGame: no player seat for this match ("+(code.empty()?std::string("bad answer"):code)+"); playing without a signed identity.");
    }
    start();
  },4000);
}
void Match::connect(const std::string& room) {
  Object req; req.str("ticket",str(ticket_,"ticket"));
  if (!room.empty()) req.str("room",room);
  if (phase_=="queue") req.flag("accept",true);
  connError_.clear();
  ask("netOpen",req.text(),[this](const V& a){
    const auto* r=a.get("result");
    if (a.flag("ok")!=true || !r) {
      if (phase_=="matched") { platform_.log("YouGame: room socket rejoin refused ("+str(a,"code")+"); trying again"); return rejoin(); }
      return fail(refusal("netOpen",a));
    }
    conn_=r->integer("conn",1,9007199254740991LL).value_or(0); pingAt_=loop_.now();
    if (!conn_ && phase_=="matched") return rejoin();
    if (!conn_) return fail("Couldn't open the match's room.");
  });
}
void Match::send(int64_t conn,const std::string& data) { if (conn) ask("netSend",Object().num("conn",conn).str("data",data).text()); }
void Match::peerSend(const std::string& k,const std::string& v) { send(conn_,Object().str("t","msg").raw("d",Object().str("k",k).str("v",v).text()).text()); }
void Match::frame(const V& f,bool held) {
  const auto t=str(f,"t"), wire=str(f,"type"), kind=t.empty()? wire:t;
  if (held) {
    if (kind!="cancelled" || str(f,"reason")!="didnt-start" || phase_=="matched") return;
    if (phase_=="room" && !requeue_) tellMatchFailed("Your opponent couldn't start the match.","peer_no");
    const auto conn=std::exchange(held_,0); proposal_.clear(); requeue_=false;
    ++generation_; endRoom(); conn_=conn; pingAt_=loop_.now(); show("queue","Couldn't reach the other player. Searching again...");
    if (paused_) send(conn_,Object().str("type","pause").text());
    seat(); return;
  }
  // An open socket can still be refused. Only the room's welcome ends the retry.
  if (droppedAt_ && kind=="welcome") {
    platform_.log("YouGame: room socket back after "+std::to_string(loop_.now()-droppedAt_)+" ms");
    droppedAt_=0; rejoinDelay_=0;
  }
  if (phase_=="queue" && kind=="proposal") {
    const auto p=str(f,"id"); if (!proposal(p)) return;
    // Held (the game's own matchmaker has a proposal of its own): rooms answered this one with our pause
    // (queue-accept.ts), and a decline would end the search, so it is left alone.
    if (paused_ || !accepted_.empty()) return;
    send(conn_,Object().str("type","accept").str("proposal",p).text());
    resumeUntil_=0; accepted_=p; show("queue",text_); return;
  }
  if (phase_=="queue" && kind=="cancelled") {
    // Our accepted proposal fell through (declined, or an accept timed out): back to searching.
    if (!accepted_.empty() && str(f,"proposal")==accepted_) { resumeUntil_=0; accepted_.clear(); show("queue",text_); }
    return;
  }
  if (phase_=="queue" && (kind=="matched" || kind=="go")) {
    // Rooms may replay a go on the replacement socket, even before a waiting frame.
    const auto p=str(f,"proposal");
    if (paused_ || (kind=="go" && (accepted_.empty() || accepted_!=p))) return;
    resumeUntil_=0; accepted_.clear();
    // TODO(crossplay row 20): slots 0/1, players() and the link handshake still assume one remote.
    room_=str(f,"room"); player_=static_cast<int>(f.integer("slot",0,1).value_or(1)); equiv_=equivTags(f.get("equiv"),lower(active_.fingerprint)); framed_=true;
    if (kind=="go") { closeHeld(); held_=std::exchange(conn_,0); proposal_=p; goAt_=heldPingAt_=loop_.now(); }
    else closeConn(conn_);
    roomAt_=loop_.now(); show("room","Opponent found. Starting the match...");
    if (room_.empty()) return failMatch("YouGame didn't name a match room.",true);
    // Rooms remembers a go's renewed ticket itself. Passing it explicitly also supports an app broker.
    if (!str(f,"ticket").empty()) {
      auto v=ticket_; for (auto& [k,value]:v.object) if (k=="ticket") value=parse(json::quote(str(f,"ticket"))); ticket_=std::move(v);
    } else if (loop_.now()-ticketAt_>180000) return ticket(true);
    connect(room_); return;
  }
  if (kind=="search-error") { V a=f; a.object.emplace_back("error",parse(json::quote(str(f,"message")))); return fail(words(a)); }
  if (kind=="msg") { if (str(f,"from")==peer_) if (const auto* d=f.get("d")) peer(*d); return; }
  if (f.get("players")) { if (kind=="welcome") me_=str(f,"me"); players(f); }
}
void Match::players(const V& f) {
  if (phase_!="room" || me_.empty()) return;
  std::string peerId,peerName; const auto* ps=f.get("players");
  if (ps) for (const auto& p:ps->array) { auto id=str(p,"id"); if (!id.empty() && id!=me_ && peerId.empty()) { peerId=id; peerName=str(p,"name"); } }
  peerName_=peerName; // the room's name for the opponent: the matched status's "opponent" ("" when the room names none)
  if (peerId==peer_) return;
  if (!peerId.empty()) { stopPreparing(true); preparingSince_=0; }
  // A new opponent gets a new session: never reuse the secret agreed with the last one.
  peer_=peerId; wipe(secret_); ready_=false;
  if (rr_) omc_rr_peer(rr_,peer_.empty()?nullptr:peer_.c_str()); // its capability goes out before our LINK answer
  if (peer_.empty()) { if (!room_.empty()) failMatch("Your opponent left.",false,"peer_no"); return; }
  if (room_.empty()) { const auto host=str(f,"host"); player_=(host.empty()?me_<peer_:host==me_)?0:1; }
  openLink();
  if (player_==1) peerSend("want");
  else {
    if (secret_.empty()) { auto s=platform_.random(10); if (s.size()!=10) { wipe(s); peerSend("failed"); return failMatch("The match couldn't start.",true); } secret_=matchHex(s); wipe(s); }
    sendCode();
  }
}
// The app's {"type":"roomPreparing","room","name","percent"} push: an invited friend is downloading or copying the build
// to join this friend room. The room says so and waits: each word counts for 60 s, 15 minutes at most from the first;
// {"done":true} (their game is starting, or they gave up) ends it. After it ends the game's usual wait starts again.
void Match::preparing(const V& p) {
  if (phase_!="room" || !room_.empty() || friendRoom_.empty() || !peer_.empty() || str(p,"room")!=friendRoom_) return;
  if (p.flag("done")==true) { stopPreparing(true); preparingSince_=0; return; }
  const auto now=loop_.now();
  if (!preparingSince_) preparingSince_=now;
  if (now-preparingSince_>=900000) return;
  preparingAt_=now;
  auto name=str(p,"name");
  if (name.size()>40) { name.resize(40); while (!name.empty() && (static_cast<unsigned char>(name.back())&0xC0)==0x80) name.pop_back(); if (!name.empty() && static_cast<unsigned char>(name.back())>=0xC0) name.pop_back(); }
  for (auto& c:name) if (static_cast<unsigned char>(c)<0x20) c=' ';
  if (name.empty()) name="Your friend";
  const auto percent=p.integer("percent",0,100);
  show("room",name+" is getting the game"+(percent?", "+std::to_string(*percent)+"%":"..."));
}
std::string Match::refusal(const std::string& type,const V& a) {
  if (str(a,"error").rfind("Unknown request",0)==0) platform_.log("YouGame: this app doesn't know the request \""+type.substr(0,32)+"\"; update YouGame.");
  return words(a);
}
void Match::stopPreparing(bool again) {
  if (!preparingAt_) return;
  preparingAt_=0;
  if (again && phase_=="room") show("room",searchText_);
}
void Match::peer(const V& m) {
  const auto k=str(m,"k"); const auto* field=m.get("v"); const std::string empty;
  const auto& v=field && field->type==V::Type::String?field->string:empty;
  if (k=="link") { if (v=="yes" || v=="no") peerLink_=v; return start(); }
  if (k=="failed" && phase_=="room")
    return failMatch("Your opponent's copy couldn't start the match.",false,"peer_no");
  if (player_==0) {
    if (k=="want" && !secret_.empty()) sendCode();
    else if (k=="got" && !secret_.empty()) { ready_=true; start(); }
  } else if (k=="code" && phase_=="room") {
    // A join code from any copy; a 64-digit hex secret from copies of the first match API.
    auto raw=unhex(v);
    if (raw.size()!=32) { wipe(raw); raw=matchCodeSecret(v); }
    if (raw.size()!=32 && raw.size()!=10) { wipe(raw); return; }
    auto code=matchHex(raw); wipe(raw);
    // A duplicate must never replace a live match's secret.
    if (!secret_.empty() && secret_!=code) { wipe(code); return; }
    wipe(secret_); secret_=code; wipe(code); peerSend("got"); ready_=true; start();
  }
}
void Match::sendCode() {
  auto raw=unhex(secret_); auto code=raw.size()==10?matchJoinCode(raw):secret_; wipe(raw);
  peerSend("code",code); wipe(code);
}
void Match::openLink() {
  closeLink(); myLink_.clear(); peerLink_.clear(); peerSilent_=false; linkClose_.clear(); linkAt_=loop_.now();
  if (!links_ || active_.peerFault==MatchConfig::PeerFault::Drop) return settle(false);
  { std::lock_guard lock(snapshot_); if (!given_.expired()) return; }
  opening_=true;
  const auto run=linkRun_;
  ask("directAttach","{}",[this,run](const V& a){
    if (run!=linkRun_ || !myLink_.empty()) return;
    opening_=false;
    const auto* r=a.get("result");
    if (a.flag("ok")!=true || !r) return settle(false);
    const auto handles=dump(*r);
    if (!channel_ || handles!=channelHandles_) { channel_=channelOpen_(*r); channelHandles_=handles; }
    if (!channel_) return settle(false);
    opening_=true;
    ask("directOpen",Object().num("conn",conn_).str("peer",peer_).text(),[this,run,local=guest()](const V& a){
      const auto* result=a.get("result");
      if (run!=linkRun_ || !myLink_.empty()) {
        if (a.flag("ok")==true && result) closeDirect(result->integer("link",1,65535).value_or(0),local);
        return;
      }
      opening_=false; const auto* r=result;
      if (a.flag("ok")!=true || !r) return settle(false);
      const auto id=r->integer("link",1,65535).value_or(0);
      if (!id) return settle(false);
      auto link=std::make_shared<Link>(); link->local=local; link->id=uint16_t(id); link->channel=channel_; link->self=link;
      std::lock_guard lock(snapshot_); current_=std::move(link);
    });
  });
}
void Match::settle(bool up) { myLink_=up?"yes":"no"; peerSend("link",myLink_); start(); }
void Match::start() {
  if (phase_!="room" || !ready_ || myLink_.empty() || peerLink_.empty() || askingSeat_) return;
  const bool mine=current_ && myLink_=="yes";
  if (!mine || peerLink_!="yes") {
    // No direct link on one side or both: the room carries the match when both copies and the room can.
    omc_link relay{};
    const int theirs=peerSilent_?OMC_RR_SILENT:peerLink_=="yes"?OMC_RR_YES:OMC_RR_NO;
    if (active_.peerFault==MatchConfig::PeerFault::Drop || !rr_ ||
        omc_rr_start(rr_,mine?OMC_RR_YES:OMC_RR_NO,theirs,linkClose_.empty()?nullptr:linkClose_.c_str(),&relay)!=1) {
      if (const char* why=rr_?omc_rr_fail_reason(rr_):nullptr) platform_.log(std::string("YouGame: the match didn't start (")+why+").");
      return failMatch("YouGame couldn't connect you to your opponent. Please try again.",myLink_=="no");
    }
    closeLink(); // a half-working direct link of ours is done with
    auto link=std::make_shared<Link>(); link->channel=std::make_shared<RelayChannel>(relay); link->relay=true; link->self=link;
    std::lock_guard lock(snapshot_); current_=std::move(link);
  } else if (rr_) omc_rr_start(rr_,OMC_RR_YES,OMC_RR_YES,nullptr,nullptr); // the room's carrier report: direct
  auto bytes=ticketBytes();
  wipe(sessionSeed_); wipe(identity_); wipe(secret_);
  wipe(findSeed_); // request_ still identifies this seat for room renewals
  before_.clear(); // receipts already waiting don't prove this match started
  if (!config_.dataDir.empty()) for (auto& f:platform_.listFiles(utf8(utf8Path(config_.dataDir)/"Receipts"),".receipt")) before_.insert(std::move(f));
  // Publish phase, ticket and link handoff together: the frame thread can call link immediately.
  std::lock_guard lock(snapshot_);
  current_->silent=active_.peerFault==MatchConfig::PeerFault::Silent;
  shownPhase_=phase_="matched"; opponent_=peerName_; status_=Object().str("phase","matched").str("text","Match ready.").str("opponent",opponent_).text(); text_="Match ready."; ++shown_;
  wipe(output_); output_=bytes; wipe(bytes); handed_=false; failed_=false; taken_=false;
}
// The only serializer of a driver's launch variables. No transport addresses with a YouGame link.
std::string Match::ticketBytes() const {
  std::string out;
  out.reserve(1700+secret_.size()+identity_.size()+voucher_.size()+active_.fingerprint.size()+playerName_.size()+room_.size()+friendRoom_.size()+str(ticket_,"queue").size());
  const auto put=[&](const char* k,const std::string& v){ auto s=clean(v); out+=k; out+='='; out+=s; out+='\n'; wipe(s); };
  put("OMC_SECRET",secret_); put("OMC_MACHINE",std::to_string(player_));
  // Site-supplied fields are capped so a ticket always fits a version-2 event (8 KB).
  put("OMC_TICKET_ID",capped(room_.empty()?friendRoom_:room_,256));
  put("OMC_MODE",capped(str(ticket_,"queue").empty()?mode_:str(ticket_,"queue"),256));
  put("OMC_SEATS",std::to_string(active_.seats));
  if (unhex(active_.fingerprint).size()==32) put("OMC_FINGERPRINT",lower(active_.fingerprint)); // the same case as OMC_EQUIV's tags
  // Only when the site signed a group for these two builds: a go frame's, else the ticket result's.
  // A queue frame's say is final (none = same build); the ticket result's group is only for a room
  // no frame named (a friend's room), where the site knew both players when it issued the ticket.
  if (unhex(active_.fingerprint).size()==32)
    if (const auto eq=framed_?equiv_:equivTags(ticket_.get("equiv"),lower(active_.fingerprint)); !eq.empty()) put("OMC_EQUIV",eq);
  // libomc 73e16d0+: an OMC_ line it can't keep refuses the whole ticket, so send only what's valid.
  if (identity_.size()==272) {
    put("OMC_IDENTITY",identity_);
    // The site's voucher for seat 0 (up to 1024 bytes); the driver reads it only beside an identity.
    if (!voucher_.empty() && voucher_.size()<=2048 && !unhex(voucher_).empty()) put("OMC_VOUCHER",voucher_);
  }
  put("OMC_PLAYER_NAME",playerName_.empty()?"Player":capped(playerName_,256));
  return out;
}
void Match::closeConn(int64_t& c) { closeSocket(std::exchange(c,0),guest()); }
void Match::closeSocket(int64_t id,bool local) {
  if (id) ask("netClose",Object().num("conn",id).num("code",1000).str("reason","left").text(),{},30000,local);
}
void Match::closeHeld() { proposal_.clear(); closeConn(held_); }
void Match::closeLink() {
  ++linkRun_; opening_=false;
  std::shared_ptr<Link> old;
  { std::lock_guard lock(snapshot_); old=std::move(current_); }
  if (old && !old->relay) closeDirect(old->id,old->local);
}
// Only this client owns directOpen's ids. Its request goes to the same broker, even on a
// late answer after cancel. The game gets an opaque omc_link, never a second close to send.
void Match::closeDirect(int64_t id,bool local) {
  if (id) ask("directClose",Object().num("link",id).text(),{},30000,local);
}
void Match::endRoom() {
  if (rr_) omc_rr_end(rr_); // a relayed match's link stops; its totals are logged
  if (conn_) send(conn_,phase_=="queue"?"{\"t\":\"cancel\"}":"{\"t\":\"leave\"}");
  closeLink(); closeConn(conn_); room_.clear(); friendRoom_.clear(); equiv_.clear(); framed_=false; me_.clear(); peer_.clear(); peerName_.clear();
  wipe(secret_); wipe(sessionSeed_); wipe(identity_); myLink_.clear(); peerLink_.clear(); peerSilent_=false; linkClose_.clear();
  player_=-1; ready_=false; droppedAt_=rejoinAt_=0; rejoinDelay_=0; preparingAt_=preparingSince_=0;
  resetSnapshot();
}
void Match::cancel() {
  // Invalidate callbacks first, including a late netOpen/directOpen (line closes their resources).
  ++generation_;
  endRoom(); closeHeld(); finding_=signing_=requeue_=askingSeat_=paused_=false; resumeUntil_=0; accepted_.clear();
  receiptSeen_=false; voucher_.clear(); ticket_=V{}; wipe(request_); wipe(findSeed_);
  show("idle","");
}
void Match::hold(bool paused) {
  if (mode_!="queue" || phase_=="idle" || paused_==paused) return;
  paused_=paused;
  if (phase_=="queue" && conn_) send(conn_,Object().str("type",paused? "pause":"resume").text());
}
void Match::over(bool closing) {
  // File-based drivers already left durable receipts. Never enumerate a
  // potentially unbounded directory on close. The next idle sweep logs them.
  if (!closing && phase_=="matched") sweepReceipts(true);
  if (onOver) onOver();
  // libomc has no session-connected callback in this table. A receipt proves this was a match;
  // a driver releasing its link without one may have failed before its first checkpoint.
  if (!closing && phase_=="matched" && !receiptSeen_ && held_ && proposal(proposal_) && loop_.now()-goAt_<90000)
    send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
  cancel();
}
// Report before endRoom clears the link answers. A game may never see a failed status:
// an automatic retry can go straight from room to queue between two polls.
void Match::tellMatchFailed(const std::string& text,const char* reason) {
  if (!reason) {
    if (myLink_=="no") reason="link_no";
    else if (peerSilent_) reason="peer_silent";
    else if (peerLink_=="no") reason="peer_no";
    else if (!myLink_.empty() && peerLink_.empty()) reason="peer_silent";
    else reason="other";
  }
  auto body=Object().str("room",room_.empty()?friendRoom_:room_).flag("queued",!room_.empty())
                    .str("reason",reason).str("text",capped(text,199));
  if (!linkClose_.empty()) body.str("link",linkClose_);
  ask("matchFailed",body.text());
}
void Match::fail(const std::string& text,const char* reason) {
  if (phase_=="room" || signing_) tellMatchFailed(text,signing_?"signin":reason);
  cancel(); show("idle",text,text);
}
void Match::searchAgain() { show("queue","Couldn't reach the other player. Searching again..."); ticket(); }
void Match::failMatch(const std::string& message,bool ours,const char* reason) {
  if (room_.empty()) return fail(message,reason);
  tellMatchFailed(message,reason);
  const bool tell=ours && held_ && proposal(proposal_) && loop_.now()-goAt_<90000;
  if (tell) send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
  endRoom(); ++generation_;
  show("queue",message+" Searching again...");
  if (tell) { requeue_=true; requeueAt_=loop_.now(); }
  else { closeHeld(); searchAgain(); }
}
void Match::rejoin() {
  // Try on the next tick, then back off while the direct link keeps its 20 s grace.
  const auto now=loop_.now();
  if (!droppedAt_) droppedAt_=now;
  rejoinAt_=now+rejoinDelay_;
  rejoinDelay_=rejoinDelay_?std::min(2000,rejoinDelay_*2):250;
}
void Match::disconnected() { broker_=links_=false; channel_.reset(); if (phase_!="idle") fail("YouGame closed."); }
// A driver that writes its receipts to files (libomc's driver without host.receipt) needs no game
// code: upload each one while no match is starting, and delete it once YouGame has it.
void Match::sweepReceipts(bool ending) {
  if (config_.dataDir.empty() || !broker_) return; // first sweep as soon as YouGame answers
  sweepAt_=loop_.now();
  for (const auto& path:platform_.listFiles(utf8(utf8Path(config_.dataDir)/"Receipts"),".receipt")) {
    if (sending_.count(path) || refused_[path]>=3) continue;
    if (auto it=retryAt_.find(path); it!=retryAt_.end()) {
      if (it->second>loop_.now()) continue;
      retryAt_.erase(it);
    }
    auto bytes=platform_.readFile(path,32768);
    if (bytes.empty()) continue;
    const bool ended=ending && !before_.count(path);
    if (ended) {
      receiptSeen_=true; closeHeld(); // this match left a receipt: it started
      if (withoutApp_ && onResult) onResult(bytes);
    }
    sending_.insert(path);
    // ended: the match that just finished (its replay goes with it), never a leftover from an earlier run.
    auto o=Object().str("receipt",matchHex(bytes)).flag("file",true); if (ended) o.flag("ended",true);
    ask("matchReceipt",o.text(),[this,path,digest=sha256Hex(bytes,{})](const V& a){
      sending_.erase(path);
      if (a.flag("ok")==true) {
        if (sha256Hex(platform_.readFile(path,32768),{})==digest) platform_.removeFile(path);
        refused_.erase(path); platform_.log("YouGame: match result uploaded.");
      }
      else if (const auto seconds=a.integer("retryAfter",1,INT32_MAX)) retryAt_[path]=loop_.now()+1000LL * *seconds;
      else if (str(a,"code")!="noAnswer" && str(a,"code")!="queued") { ++refused_[path]; platform_.log("YouGame: signed result upload was not accepted."); }
    });
  }
}
void Match::receipt(const std::string& bytes) {
  if (bytes.empty() || bytes.size()>32768) return;
  if (withoutApp_ && onResult) onResult(bytes);
  receiptSeen_=true; closeHeld();
  ask("matchReceipt",Object().str("receipt",matchHex(bytes)).flag("ended",true).text(),[this](const V& a){
    platform_.log(a.flag("ok")==true?"YouGame: match result uploaded.":"YouGame: signed result upload was not accepted.");
  });
}
bool Match::line(const std::string& line,Broker source) {
  const auto at=line.find('{'); if (at==std::string::npos) return false;
  const auto v=parse(line.substr(at));
  if (auto id=v.integer("re",0x100000000LL,9007199254740991LL)) {
    const auto it=pending_.find(*id); if (it==pending_.end()) return true;
    auto p=std::move(it->second); pending_.erase(it);
    if (v.flag("ok")==true) if (const auto* r=v.get("result")) {
      if (p.type=="netOpen") connections_.insert(r->integer("conn",1,9007199254740991LL).value_or(0));
      if (p.type=="directOpen") linkIds_.insert(r->integer("link",1,65535).value_or(0));
    }
    if (p.generation!=generation_ && !p.always) {
      if (v.flag("ok")==true) if (const auto* r=v.get("result")) {
        if (p.type=="netOpen") closeSocket(r->integer("conn",1,9007199254740991LL).value_or(0),p.local);
        if (p.type=="directOpen") closeDirect(r->integer("link",1,65535).value_or(0),p.local);
      }
      return true;
    }
    if (p.done) p.done(v);
    return true;
  }
  const auto* push=v.get("push"); if (!push) return false;
  const auto type=str(*push,"type");
  if (type=="join" && !str(*push,"room").empty()) {
    joinedHello_=true;
    find("room",config_.roomTarget(*push)); return false;
  }
  if (type=="roomPreparing") { preparing(*push); return false; }
  if (type=="signedIn" && signing_) { signing_=false; show("queue",searchText_); hello(); ticket(); }
  if ((type=="signInFailed" || type=="signInExpired") && signing_) fail("Couldn't sign in. Try again.");
  // A close from the other broker may reuse the current connection number.
  if ((type=="net" || type=="direct" || type=="netEnd") && source!=Broker::Current &&
      (source==Broker::Local)!=guest()) return false;
  if (type=="netEnd") { disconnected(); return false; }
  if (type=="direct") {
    const auto id=push->integer("link",1,65535).value_or(0);
    if (id && current_ && !current_->relay && current_->id==id) {
      if (str(*push,"event")=="close") {
        linkClose_=str(*push,"code");
        // A pair that can relay settles this in start(), once both LINK answers are in. A link we already called
        // working can't be taken back: that match fails as before.
        const bool relay=rr_ && omc_rr_can_relay(rr_);
        if (phase_=="room" && relay && myLink_.empty()) settle(false);
        else if (phase_=="room" && (!relay || myLink_=="yes"))
          failMatch("The match's link closed.",true,linkClose_=="room_closed"?"room_closed":
                    linkClose_=="peer_left"?"peer_no":linkClose_=="peer_silent"?"peer_silent":"link_no");
        else if (phase_=="matched" && !receiptSeen_ && held_ && proposal(proposal_) && loop_.now()-goAt_<90000) {
          send(held_,Object().str("type","didnt-start").str("proposal",proposal_).text());
          proposal_.clear();
        }
      }
      return true;
    }
    return linkIds_.count(id)!=0;
  }
  if (type!="net") return false;
  const auto c=push->integer("conn",1,9007199254740991LL).value_or(0);
  if (!c || (c!=conn_ && c!=held_)) return connections_.count(c)!=0;
  const auto event=str(*push,"event");
  if (event=="message") {
    const auto data=str(*push,"data");
    if (c==conn_ && rr_) {
      const int r=omc_rr_frame(rr_,data.data(),data.size());
      if (r==OMC_RR_TAKEN) return true;
      // The other player left a relayed match: its link stops, and the driver ends the match as on a lost peer.
      if (r==OMC_RR_PEER_LEFT) { omc_rr_end(rr_); return true; }
    }
    frame(parse(data),c==held_);
  }
  else if (event=="open" && c==conn_) {
    pingAt_=loop_.now();
    // A search pings at once and then every 5 s, so rooms knows its pace from the start and leaves a search whose socket
    // died without its close out of proposals (a few seconds offline right after it joined included).
    if (phase_=="queue" && paused_) send(conn_,Object().str("type","pause").text());
    if (phase_=="queue") send(conn_,Object().str("t","ping").num("at",pingAt_-ticketAt_).text());
  }
  else if (event=="error" && c==conn_) connError_=str(*push,"message");
  else if (event=="close") {
    if (c==held_) { held_=0; proposal_.clear(); if (std::exchange(requeue_,false)) searchAgain(); }
    else {
      conn_=0;
      if (rr_) omc_rr_socket(rr_,0); // a relayed match's packets drop until the room is back
      if (phase_=="matched" && current_) {
        if (!droppedAt_) platform_.log("YouGame: room socket closed (code "+std::to_string(push->integer("code",0,65535).value_or(0))+"); requesting a fresh ticket");
        rejoin();
      }
      else if (phase_=="queue" && push->integer("code",0,65535)==1006 && (!accepted_.empty() || loop_.now()-ticketAt_>10000)) {
        // A cancellation may go to the lost socket. Hold through rooms' 60 s replay window.
        if (!accepted_.empty() && !resumeUntil_) resumeUntil_=loop_.now()+60000;
        searchAgain();
      }
      else if (phase_=="room") failMatch(connError_.empty()?"The match's room closed.":connError_,true,"room_closed");
      else fail(connError_.empty()?"Couldn't reach YouGame. Check your connection.":connError_);
    }
  }
  return true;
}
bool Match::finishLink(bool closing) {
  if (phase_!="matched" || !current_ || !current_->finished) return false;
  bool taken; { std::lock_guard lock(snapshot_); taken=taken_; }
  if (!taken) { closeLink(); return false; }
  over(closing);
  return true;
}
void Match::tick() {
  const auto now=loop_.now();
  std::vector<int64_t> expired;
  for (const auto& [id,p]:pending_) if (p.until<=now) expired.push_back(id);
  for (auto id:expired) line("yg "+Object().num("re",id).flag("ok",false).str("code","noAnswer").str("error","YouGame didn't answer. Try again.").text());
  if (resumeUntil_ && now>=resumeUntil_) {
    resumeUntil_=0;
    if (phase_=="queue" && !accepted_.empty()) { accepted_.clear(); show("queue",text_); }
  }
  if (finding_ && now-helloAt_>=5000) {
    if (helloTries_<6) hello(); else fail(active_.slug.empty()?NO_SLUG:"Online play through YouGame isn't available for this copy right now.");
  }
  if (conn_ && now-pingAt_>=5000) { pingAt_=now; send(conn_,Object().str("t","ping").num("at",phase_=="queue"?now-ticketAt_:0).text()); }
  if (held_ && now-heldPingAt_>=15000) { heldPingAt_=now; send(held_,Object().str("t","ping").num("at",now-goAt_).text()); }
  if (held_ && now-goAt_>100000) closeHeld();
  if (requeue_ && now-requeueAt_>=5000) { requeue_=false; closeHeld(); searchAgain(); }
  if (phase_=="room" && !peer_.empty()) {
    if (myLink_.empty()) {
      const auto s=current_? current_->channel->state(current_->id):MatchChannel::Connecting;
      if (s!=MatchChannel::Connecting || now-linkAt_>22000) settle(s==MatchChannel::Up);
      else if (!current_ && !opening_) {
        bool released; { std::lock_guard lock(snapshot_); released=given_.expired(); }
        if (released) { const auto since=linkAt_; openLink(); linkAt_=since; }
      }
    } else if (peerLink_.empty() && ready_ && now-linkAt_>27000) { peerLink_="no"; peerSilent_=true; start(); }
  }
  if (preparingAt_ && (now-preparingAt_>60000 || now-preparingSince_>=900000)) stopPreparing(true);
  if (phase_=="room" && !ready_ && !room_.empty() && now-roomAt_>60000) failMatch("Your opponent didn't arrive. Try again.",true,"peer_silent");
  if (rr_ && omc_rr_relaying(rr_)) omc_rr_pump(rr_);
  if (finishLink()) return;
  if (phase_!="room" && phase_!="matched" && now-sweepAt_>=(phase_=="idle"?5000:30000)) sweepReceipts(false);
  if (phase_=="matched" && droppedAt_) {
    if (now-droppedAt_>=20000) {
      platform_.log("YouGame: room socket didn't come back in 20 s; leaving the room");
      return cancel();
    }
    if (!conn_ && rejoinAt_ && now>=rejoinAt_) {
      rejoinAt_=0;
      // A guest's POST gets a ticket. Only opening the queue socket would start a new search.
      ticket(true);
    }
  }
}
int Match::take(void* out,size_t cap) {
  std::lock_guard lock(snapshot_);
  if (failed_) return -1;
  if (output_.empty() || !handed_) return 0; // link must reach the driver before it can consume a ticket
  if (!out || cap<output_.size()) {
    status_=Object().str("phase",phase_).str("text","Match ready.").str("opponent",opponent_).str("error","The match ticket buffer is too small; use a larger buffer.").text();
    return -2; // keep it for a larger buffer
  }
  const auto n=output_.size(); std::memcpy(out,output_.data(),n); wipe(output_); taken_=true; status_=Object().str("phase",phase_).str("text","Match ready.").str("opponent",opponent_).text(); return int(n);
}
int Match::status(char* out,size_t cap) const {
  std::lock_guard lock(snapshot_);
  if (!out || cap<=status_.size()) return -int(status_.size()+1);
  std::memcpy(out,status_.c_str(),status_.size()+1); return int(status_.size());
}
int Match::link(void* out) {
  std::lock_guard lock(snapshot_);
  if (!out || !current_ || handed_ || phase_!="matched") return 0;
  const auto calls=current_->give(); std::memcpy(out,&calls,sizeof calls); handed_=true; given_=current_; return 1;
}
int Match::next(std::string& phase,std::string& text,void* link,std::string& ticket,size_t max) {
  wipe(ticket); // the caller's previous ticket
  std::lock_guard lock(snapshot_);
  phase=shownPhase_; text=text_;
  const bool changed=shown_!=seen_; seen_=shown_;
  if (failed_) return changed?3:0;
  if (link && current_ && !handed_ && phase_=="matched" && output_.size()>max) {
    wipe(output_); failed_=true; text_="The match ticket is too large for this game."; ++shown_; // never a silent hang
    status_=Object().str("phase",phase_).str("text",text_).str("error",text_).text();
    phase=phase_; text=text_; seen_=shown_; return 3;
  }
  if (link && current_ && !handed_ && phase_=="matched" && !output_.empty()) {
    const auto calls=current_->give(); std::memcpy(link,&calls,sizeof calls);
    handed_=true; given_=current_; ticket=output_; wipe(output_); taken_=true;
    return 2;
  }
  return changed?1:0;
}
} // namespace ygonline
