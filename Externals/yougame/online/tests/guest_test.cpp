// A guest queue search (POST /api/omc/queue, no YouGame account) through the real Match, Host and Rooms against a fake
// site and rooms server: the signed bytes against vectors from the web route's own functions, the request, the signed
// socket opened exactly as answered, the clock re-signs, refusals and the queue phase up to the room.
#include "match.hpp"
#include "host.hpp"
#include "omc_sign.hpp"
#include "monocypher-ed25519.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
using namespace ygonline;
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
namespace {
using V=json::Value;
V value(const std::string& s) { auto v=json::parseLoose(s); CHECK(v); return *v; }
std::string str(const V& v,const char* k) {return v.str(k).value_or("");}
int64_t num(const V& v,const char* k) {return v.integer(k,0,9007199254740991LL).value_or(0);}
std::string hexOf(const std::string& b) {std::string o;for(unsigned char c:b){o+="0123456789abcdef"[c>>4];o+="0123456789abcdef"[c&15];}return o;}
std::string unb64(const std::string& s) {
  const std::string a="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;uint32_t bits=0;int n=0;
  for(char c:s){if(c=='=')break;const auto i=a.find(c);CHECK(i!=std::string::npos);bits=bits<<6|uint32_t(i);n+=6;if(n>=8){n-=8;out+=char(bits>>n&255);}}
  return out;
}
bool verifies(const std::string& sig,const std::string& pub,const std::string& msg) {
  return sig.size()==64 && pub.size()==32 &&
    crypto_ed25519_check(reinterpret_cast<const uint8_t*>(sig.data()),reinterpret_cast<const uint8_t*>(pub.data()),reinterpret_cast<const uint8_t*>(msg.data()),msg.size())==0;
}
std::string header(const Headers& h,const char* name) {for(const auto& [k,v]:h)if(k==name)return v;return "";}
// The four signed headers verify over `url` and `body`; returns the session key.
std::string checkSigned(const Headers& h,const std::string& url,const std::string& body) {
  CHECK(h.size()==4 && h[0].first=="omc-time" && h[1].first=="omc-nonce" && h[2].first=="omc-session" && h[3].first=="omc-sig");
  CHECK(header(h,"omc-nonce").size()==24 && header(h,"omc-nonce").find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")==std::string::npos);
  const auto pub=unb64(header(h,"omc-session"));
  CHECK(verifies(unb64(header(h,"omc-sig")),pub,omcQueueBytes(url,header(h,"omc-time"),header(h,"omc-nonce"),body)));
  CHECK(!verifies(unb64(header(h,"omc-sig")),pub,omcQueueBytes(url+"x",header(h,"omc-time"),header(h,"omc-nonce"),body)));
  return pub;
}

// Vectors from web lib/omc-queue.ts's signing and delegation functions (seed(n): byte n, 32 times).
void vectors() {
  const auto seed=[](char n){return std::string(32,n);};
  const OmcSession session(seed(3)), player(seed(1));
  CHECK(session.ok() && omcBase64(session.publicKey())=="7UkoxijRwsbq6QM4kFmVYSlZJzpcY/k2NsFGFKyHN9E=");
  CHECK(omcBase64(player.publicKey())=="iojj3XQJ8ZX9UtstPLpdcspnCb8dlBIb83SIAbQPb1w=");
  const std::string url="https://staging.yougame.co/api/omc/queue", body="{\"game\":\"project-rollback\",\"x\":1}";
  CHECK(hexOf(omcQueueBytes(url,"1800000000","abcdefghijklmnopqrstuvwx",body))==
    "6f6d632071756575653168747470733a2f2f73746167696e672e796f7567616d652e636f2f6170692f6f6d632f71756575650031383030303030303030006162636465666768696a6b6c6d6e6f70717273747576777800b7f53d99aff40ae985c6e009d13814e0acf5429b84050ff87709935791a5e188");
  auto h=session.headers(url,body,1800000000,"abcdefghijklmnopqrstuvwx");
  CHECK(header(h,"omc-time")=="1800000000" && header(h,"omc-nonce")=="abcdefghijklmnopqrstuvwx" && header(h,"omc-session")=="7UkoxijRwsbq6QM4kFmVYSlZJzpcY/k2NsFGFKyHN9E=");
  CHECK(header(h,"omc-sig")=="XV1KEv3+zR6P0gnnKC2/3GGbva2W+8XiCBpYBgItdv9kHhiqMuZdH1JiR28gO6Ra/qdVejAKlh21JCA6cstdAw==");
  h=session.headers("wss://rooms-staging.yougame.co/match?ticket=eyJwIjoiYSJ9.c2ln&accept=1","",1800000123,"ZZZZZZZZZZZZZZZZ_-");
  CHECK(header(h,"omc-sig")=="tQbFir4XH/DT/FhviY1EXgIr4NBDYelar5OLc3Df2cy/NqA6jaE4dBNqMaIckmmOUv8y8FCZUU/Sl1S934owAg==");
  const auto d=omcDelegationBytes("pplus-3.1",session.publicKey(),0,1800003600);
  CHECK(hexOf(d)=="6f6d632064656c65673170706c75732d332e31ed4928c628d1c2c6eae90338905995612959273a5c63f93636c14614ac8737d100000000006b49e010");
  CHECK(omcBase64(player.sign(d))=="7aJughNZ5sggok6bSdSqCvZobV/6LON2ITrWChGtcL1rotyOIOf+WlIk+eTeaS/PyRhRPkpSBxtvfOT/ayntCQ==");
  CHECK(omcBase64("")=="" && omcBase64("f")=="Zg==" && omcBase64("fo")=="Zm8=" && omcBase64("\xfb\xff",true)=="-_8");
  CHECK(hexOf(omcSha256(""))=="e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(!OmcSession("short").ok());
  std::puts("guest: signature and delegation vectors ok");
}

struct Clock:Loop {
  int64_t at=1000000;
  int64_t now() const override {return at;}
  void pump() {for (int i=0;i<80;++i) turn();}
};
struct Wire {
  WsHandlers on; std::string url; Headers headers; bool withHeaders=false; std::vector<std::string> sent; bool open=true;
  std::function<void(const std::string&)> forward;  // to the other seat, through the fake room
  void message(const std::string& s) {on.message(s);}
};
struct Socket:Ws {
  std::shared_ptr<Wire> w;
  explicit Socket(std::shared_ptr<Wire> wire):w(std::move(wire)){}
  bool send(const std::string& text) override {if (!w->open) return false; w->sent.push_back(text);if(w->forward)w->forward(text);return true;}
  void close(int code,const std::string& reason) override {if(!w->open)return;w->open=false;w->on.close(code,reason,false);}
};
std::string b64url(const std::string& bytes) {auto s=omcBase64(bytes,true);return s;}
// A queue ticket as the route signs one (lib/omc-queue.ts): no account, the session key, the pool.
std::string guestTicket(const std::string& extra="") {
  return b64url("{\"p\":\"g-guest\",\"g\":\"game\",\"s\":\"session\",\"n\":\"Guest\",\"u\":null,\"m\":\"unranked\",\"q\":\"casual\",\"k\":2,\"exp\":100000"+extra+",\"ok\":{\"q\":\"pool\",\"s\":\"session\",\"k\":2}}")+".fixture";
}
struct Site:Platform {
  Clock& loop; int randomCount=0, connects=0, signedConnects=0;
  std::vector<HttpRequest> requests;
  std::vector<std::shared_ptr<Wire>> wires;
  std::map<std::string,std::string> secrets;
  std::deque<HttpReply> queueReplies;                   // the next /api/omc/queue answers; then 200 with `socket`
  std::deque<std::pair<int,std::string>> upgradeRefusals; // the next signed upgrades, answered with this status and body
  std::string socket="wss://rooms-staging.yougame.co/match?ticket="+guestTicket()+"&accept=1";
  std::vector<std::string> logs;
  explicit Site(Clock& l):loop(l){}
  int posts() const {int n=0;for(const auto& r:requests)if(r.url.find("/api/omc/queue")!=std::string::npos)++n;return n;}
  const HttpRequest& post(int i) const {int n=0;for(const auto& r:requests)if(r.url.find("/api/omc/queue")!=std::string::npos&&n++==i)return r;CHECK(false);return requests[0];}
  void http(HttpRequest r,std::function<void(HttpReply)> done) override {
    requests.push_back(r); HttpReply a; a.status=200;
    if (r.url=="https://staging.yougame.co/api/omc/queue") {
      if (!queueReplies.empty()) {a=queueReplies.front();queueReplies.pop_front();}
      else a.body=Object().str("socket",socket).str("queue","casual").str("mode","unranked").raw("player",Object().str("id","g-guest").str("name","Guest").text()).text();
    } else if (r.url.find("/api/multiplayer/ticket")!=std::string::npos) {
      const auto claims=Object().str("p","u-alice").str("g","game").str("m","unranked").str("q","casual").num("k",2).num("exp",100000);
      a.body=Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",b64url(claims.text())+".fixture").str("queue","casual").raw("player",Object().str("id","u-alice").text()).raw("room","null").text();
    } else if (r.url.find("/oauth/token")!=std::string::npos) a.body=R"({"access_token":"fixture","refresh_token":"fixture","expires_in":3600})";
    else if (r.url.find("/api/multiplayer/code")!=std::string::npos) a.body=R"({"account":"alice","name":"alice"})";
    else if (r.url.find("/api/native/builds/by-file")!=std::string::npos) a.body=R"({"build_id":"fixture","test_build":true})";
    else {a.status=404;a.body="{}";}
    done(a);
  }
  std::unique_ptr<Ws> connect(const std::string& url,size_t,WsHandlers h) override {
    ++connects;return upgrade(url,std::move(h),{});
  }
  std::unique_ptr<Ws> connectWith(const std::string& url,size_t,WsHandlers h,const Headers& headers) override {
    ++signedConnects;return upgrade(url,std::move(h),headers);
  }
  std::unique_ptr<Ws> upgrade(const std::string& url,WsHandlers h,const Headers& headers) {
    auto w=std::make_shared<Wire>();w->url=url;w->headers=headers;w->withHeaders=!headers.empty();w->on=std::move(h);wires.push_back(w);
    if (!upgradeRefusals.empty()) {
      const auto [status,body]=upgradeRefusals.front();upgradeRefusals.pop_front();w->open=false;
      loop.post([w,status=status,body=body]{ if(w->on.refused) w->on.refused(status,body); w->on.close(1006,"",true); });
    } else w->on.open();
    return std::make_unique<Socket>(w);
  }
  bool openBrowser(const std::string&) override {return true;}
  std::string random(size_t n) override {std::string s;for(size_t i=0;i<n;++i)s+=char(1+(++randomCount)%200);return s;}
  std::string loadSecret(const std::string& name) override {return secrets[name];}
  void saveSecret(const std::string& name,const std::string& v) override {secrets[name]=v;}
  std::shared_ptr<void> lock(const std::string&) override {return std::make_shared<int>(0);}
  std::string programSha256() override {return std::string(64,'a');}
  bool startLinks(Handles*,Handles*,std::function<void(std::string)>) override {return false;}
  void links(const std::string&) override {}
  void log(const std::string& text) override {logs.push_back(text);}
};
struct Channel:MatchChannel {
  State state(uint16_t) const override {return Up;}
  void send(uint16_t,const void*,size_t) override {}
  size_t read(uint16_t,uint8_t*,uint32_t) override {return 0;}
};
struct Copy {
  Clock own; Clock& loop; Site site{loop}; std::shared_ptr<Channel> channel=std::make_shared<Channel>();
  std::unique_ptr<Host> host; std::unique_ptr<Match> match; int64_t wall=1800000000;
  std::vector<V> asked;
  explicit Copy(bool signedIn=false,const char* fingerprint=nullptr,Clock* shared=nullptr):loop(shared?*shared:own) {
    if (signedIn) site.secrets["https://staging.yougame.co/game"]=Object().str("refresh","fixture").str("client","fixture").str("id","u-alice").str("name","alice").text();
    MatchConfig cfg;cfg.slug="game";cfg.version="v1";cfg.pool="test";cfg.staging=true;cfg.profile="toy@0";cfg.fingerprint=fingerprint?fingerprint:std::string(64,'F');
    host=std::make_unique<Host>(loop,site,true,[this](const std::string& text){
      auto v=value(text.substr(text.find('{')));
      if (auto* r=const_cast<V*>(v.get("result"))) if(r->get("netBroker")) for(auto& [k,item]:r->object) if(k=="app")item.boolean=false;
      if (match) match->line("yg "+dump(v)+"\n");
    });
    host->wallClock=[this]{return wall;};
    match=std::make_unique<Match>(loop,site,cfg,[this](const std::string& text){
      const auto v=value(text.substr(text.find('{')));asked.push_back(v);
      loop.post([this,text,v]{
        const auto t=str(v,"type");
        if(t=="directAttach") return answer(v,Answer::good("{\"section\":1,\"toApp\":2,\"toGame\":3}"));
        if(t=="directOpen") return answer(v,Answer::good("{\"link\":1}"));
        if(t=="directClose") return answer(v,Answer::good("{}"));
        host->line(text);
      });return true;
    },[this](const V&){return channel;});
  }
  ~Copy() {match->cancel();loop.pump();host->end();loop.pump();host.reset();}
  void answer(const V& v,Answer a) {Object out;out.num("re",num(v,"id")).flag("ok",a.ok);if(a.ok)out.raw("result",a.result);else out.str("code",a.code).str("error",a.error);match->line("yg "+out.text());}
  void pass(int64_t ms) {loop.at+=ms;loop.pump();match->tick();loop.pump();}
  void find(const char* target="{\"guest\":true}") {match->find("queue",target);loop.pump();match->tick();loop.pump();}
  V status() const {char out[2048];CHECK(match->status(out,sizeof out)>0);return value(out);}
  std::string phase() const {return str(status(),"phase");}
  bool failed() const {return phase()=="idle" && !str(status(),"error").empty();}
  bool askedType(const std::string& t) const {for(const auto& a:asked)if(str(a,"type")==t)return true;return false;}
  // Nothing secret reaches the log: no socket, ticket, signature or key.
  void quiet() const {
    for (const auto& l:site.logs) {
      CHECK(l.find("ticket=")==std::string::npos && l.find(".fixture")==std::string::npos && l.find("wss://")==std::string::npos);
      for (const auto& w:site.wires) for (const auto& [k,v]:w->headers) if (k!="omc-time") CHECK(l.find(v)==std::string::npos);
    }
  }
};

// Find → POST → the socket exactly as answered, its upgrade signed → proposal → accept → go → the room, unsigned.
void flow() {
  Copy c;c.find("{\"guest\":true,\"own_mm\":\"bo-mm\"}");
  CHECK(c.askedType("omcQueue") && !c.askedType("mpTicket"));
  for (const auto& a:c.asked) if (str(a,"type")!="omcQueue") CHECK(str(a,"omc_seed").empty());  // only the in-process host sees the key
  CHECK(c.site.posts()==1);
  const auto& r=c.site.post(0);
  CHECK(r.method=="POST" && r.type=="application/json" && r.bearer.empty());
  const auto session=checkSigned(r.headers,r.url,r.body);
  CHECK(header(r.headers,"omc-time")=="1800000000");
  const auto b=value(r.body);
  CHECK(str(b,"game")=="game" && str(b,"own_mm")=="bo-mm" && !b.get("omc_agent_test"));
  const auto* pool=b.get("pool");CHECK(pool);
  CHECK(str(*pool,"profile")=="toy@0" && unb64(str(*pool,"fingerprint"))==std::string(32,'\xff') && str(*pool,"mode")=="unranked" && str(*pool,"name")=="test");
  const auto* ids=b.get("identities");CHECK(ids && ids->array.size()==1);
  const auto& id=ids->array[0];CHECK(unb64(str(id,"session"))==session);
  const auto* seats=id.get("seats");CHECK(seats && seats->array.size()==1);
  const auto& seat=seats->array[0];const auto notAfter=num(seat,"notAfter");
  CHECK(notAfter==c.wall+12*3600);  // the host's clock, 12 h ahead: within the route's 24 h
  CHECK(verifies(unb64(str(seat,"delegation")),unb64(str(seat,"player")),omcDelegationBytes("toy@0",session,0,uint64_t(notAfter))));
  // The queue socket: exactly the answered text, through connectWith, signed with the same key and an empty body.
  CHECK(c.site.wires.size()==1 && c.site.signedConnects==1 && c.site.connects==0);
  auto q=c.site.wires[0];
  CHECK(q->url==c.site.socket && q->withHeaders);
  CHECK(checkSigned(q->headers,q->url,"")==session);
  CHECK(header(q->headers,"omc-nonce")!=header(r.headers,"omc-nonce"));
  CHECK(c.phase()=="queue");
  const std::string proposal(32,'a');
  q->message(Object().str("type","proposal").str("id",proposal).text());c.loop.pump();
  CHECK(!q->sent.empty() && str(value(q->sent.back()),"type")=="accept" && str(value(q->sent.back()),"proposal")==proposal);
  q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",0).text());c.loop.pump();
  CHECK(c.site.wires.size()==2 && c.site.connects==1 && c.site.signedConnects==1 && c.site.posts()==1);
  const auto room=c.site.wires[1];
  CHECK(!room->withHeaders && room->url.rfind("wss://rooms-staging.yougame.co/room/abcdef?ticket=",0)==0);
  // The guest seat is the key the request delegated.
  bool seatAsked=false;for(const auto& a:c.asked)if(str(a,"type")=="playerSeat"){seatAsked=true;CHECK(a.flag("guest")==true);}
  CHECK(seatAsked);
  c.quiet();
  std::puts("guest: Find, signed POST, signed socket, proposal, accept, go ok");
}

// The site's clock disagrees: signed once more by its time, and never a third time.
void queueClock() {
  {
    Copy c;c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800172800})"});c.find();
    CHECK(c.site.posts()==2 && header(c.site.post(0).headers,"omc-time")=="1800000000" && header(c.site.post(1).headers,"omc-time")=="1800172800");
    checkSigned(c.site.post(1).headers,c.site.post(1).url,c.site.post(1).body);
    CHECK(header(c.site.post(0).headers,"omc-nonce")!=header(c.site.post(1).headers,"omc-nonce"));
    // The delegation is made again by the site's clock: a computer 2 days behind would otherwise send one expired.
    const auto seatOf=[&](int i){const auto b=value(c.site.post(i).body);return b.get("identities")->array[0].get("seats")->array[0];};
    CHECK(num(seatOf(0),"notAfter")==1800000000+12*3600);
    CHECK(header(c.site.post(1).headers,"omc-time")=="1800172800" && num(seatOf(1),"notAfter")==1800172800+12*3600);
    const auto session=unb64(header(c.site.post(1).headers,"omc-session"));
    CHECK(verifies(unb64(str(seatOf(1),"delegation")),unb64(str(seatOf(1),"player")),omcDelegationBytes("toy@0",session,0,uint64_t(num(seatOf(1),"notAfter")))));
    // The socket's upgrade keeps the site's time too.
    CHECK(c.site.wires.size()==1 && header(c.site.wires[0]->headers,"omc-time")=="1800172800" && c.phase()=="queue");
  }
  {
    Copy c;c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800000500})"});c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800000900})"});
    c.find();CHECK(c.site.posts()==2 && c.failed() && c.site.wires.empty());
    c.pass(10000);CHECK(c.site.posts()==2);
  }
  std::puts("guest: queue clock re-signs once ok");
}
// Every refusal fails the Find with no second POST and no socket.
void refusals() {
  const std::vector<HttpReply> replies={
    {503,R"({"code":"matchmaking_paused","error":"Matchmaking is paused."})",0},{503,R"({"code":"multiplayer_off"})",0},{503,R"({"code":"busy"})",30},
    {403,R"({"code":"not_allowed","error":"This pool isn't open."})",0},{404,R"({"code":"unknown_game"})",0},{409,R"({"code":"conflict"})",0},
    {429,R"({"code":"rate"})",60},{400,R"({"code":"bad_request","error":"Bad request."})",0},{401,R"({"code":"bad_signature"})",0},
    {401,R"({"code":"clock"})",0},{500,"not json",0},{0,"",0}};
  for (const auto& reply:replies) {
    Copy c;c.site.queueReplies.push_back(reply);c.find();
    CHECK(c.site.posts()==1 && c.failed() && c.site.wires.empty());
    c.pass(15000);CHECK(c.site.posts()==1);
    c.quiet();
  }
  std::puts("guest: refusals fail once, no retry ok");
}
// A 200 whose socket this library won't open: another host, no accept=1, not /match, a room ticket, a fragment.
void badSockets() {
  const auto t=guestTicket();
  for (const auto& s:std::vector<std::string>{"wss://rooms.example.com/match?ticket="+t+"&accept=1","wss://rooms-staging.yougame.co/match?ticket="+t,
       "wss://rooms-staging.yougame.co/room/abcdef?ticket="+t+"&accept=1","wss://rooms-staging.yougame.co/match?ticket="+guestTicket(",\"c\":\"abcdef\"")+"&accept=1",
       "wss://rooms-staging.yougame.co/match?ticket="+t+"&accept=1#x","ws://rooms-staging.yougame.co/match?ticket="+t+"&accept=1",
       "wss://rooms-staging.yougame.co/match?ticket=not-a-ticket&accept=1",std::string()}) {
    Copy c;c.site.socket=s;c.find();
    CHECK(c.site.posts()==1 && c.failed() && c.site.wires.empty());
  }
  // Byte for byte: another order and an escaped ticket open exactly as written.
  Copy c;c.site.socket="wss://rooms-staging.yougame.co/match?accept=1&ticket="+t.substr(0,5)+"%"+hexOf(t.substr(5,1))+t.substr(6);c.find();
  CHECK(c.site.wires.size()==1 && c.site.wires[0]->url==c.site.socket && c.phase()=="queue");
  checkSigned(c.site.wires[0]->headers,c.site.socket,"");
  std::puts("guest: answered sockets checked, opened byte for byte ok");
}
// Rooms answers the upgrade 401 "clock": signed once more by its time; a second refusal fails the Find.
void socketClock() {
  {
    Copy c;c.site.upgradeRefusals.push_back({401,R"({"code":"clock","time":1800000777})"});c.find();
    CHECK(c.site.signedConnects==2 && c.site.wires.size()==2 && c.phase()=="queue");
    CHECK(c.site.wires[1]->url==c.site.socket && header(c.site.wires[1]->headers,"omc-time")=="1800000777");
    CHECK(checkSigned(c.site.wires[1]->headers,c.site.socket,"")==checkSigned(c.site.wires[0]->headers,c.site.socket,""));
    CHECK(header(c.site.wires[0]->headers,"omc-nonce")!=header(c.site.wires[1]->headers,"omc-nonce"));
    auto q=c.site.wires[1];q->message(Object().str("type","proposal").str("id",std::string(32,'b')).text());c.loop.pump();
    CHECK(!q->sent.empty() && str(value(q->sent.back()),"type")=="accept");
  }
  for (const auto& second:std::vector<std::pair<int,std::string>>{{401,R"({"code":"clock","time":1800000999})"},{401,R"({"code":"socket_signature"})"}}) {
    Copy c;c.site.upgradeRefusals.push_back({401,R"({"code":"clock","time":1800000777})"});c.site.upgradeRefusals.push_back(second);c.find();
    CHECK(c.site.signedConnects==2 && c.failed() && c.site.posts()==1);
    c.pass(15000);CHECK(c.site.signedConnects==2 && c.site.posts()==1);
  }
  for (const auto& first:std::vector<std::pair<int,std::string>>{{401,R"({"code":"socket_unsigned"})"},{403,"{}"},{401,R"({"code":"clock"})"}}) {
    Copy c;c.site.upgradeRefusals.push_back(first);c.find();
    CHECK(c.site.signedConnects==1 && c.failed() && c.site.posts()==1);
  }
  std::puts("guest: socket clock re-signs once ok");
}
// Guest mode is opt-in: a signed-in queue Find is unchanged, a guest needs the fingerprint, other modes ignore it.
void optIn() {
  {
    Copy c(true);c.find("{}");
    CHECK(c.askedType("mpTicket") && !c.askedType("omcQueue") && c.site.posts()==0);
    CHECK(c.site.wires.size()==1 && !c.site.wires[0]->withHeaders && c.site.signedConnects==0);
  }
  {
    Copy c(false,"abcd");c.find();
    CHECK(c.failed() && c.site.posts()==0 && str(c.status(),"error").find("omc_fingerprint")!=std::string::npos);
  }
  {
    Copy c(true);c.match->find("friend","{\"guest\":true,\"name\":\"bob\"}");c.loop.pump();
    CHECK(!c.askedType("omcQueue") && c.site.posts()==0);
  }
  std::puts("guest: opt-in only, signed-in path unchanged ok");
}
// A guest renews the same seat's ticket without opening another queue socket.
void rejoin() {
  Clock clock;Copy a(false,nullptr,&clock),b(false,nullptr,&clock);a.find();b.find();
  const std::string proposal(32,'a');
  int slot=0;
  for (Copy* c:{&a,&b}) {
    auto q=c->site.wires[0];q->message(Object().str("type","proposal").str("id",proposal).text());clock.pump();
    q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",slot++).text());clock.pump();
    CHECK(c->site.wires.size()==2);
  }
  auto aw=a.site.wires.back(),bw=b.site.wires.back();
  aw->forward=[w=std::weak_ptr<Wire>(bw)](const std::string& s){const auto v=value(s);if(auto x=w.lock())if(str(v,"t")=="msg")x->message(Object().str("t","msg").str("from","alice").raw("d",dump(*v.get("d"))).text());};
  bw->forward=[w=std::weak_ptr<Wire>(aw)](const std::string& s){const auto v=value(s);if(auto x=w.lock())if(str(v,"t")=="msg")x->message(Object().str("t","msg").str("from","bob").raw("d",dump(*v.get("d"))).text());};
  const char* players="[{\"id\":\"alice\"},{\"id\":\"bob\"}]";
  bw->message(Object().str("t","welcome").str("me","bob").str("host","alice").raw("players",players).text());
  aw->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",players).text());
  for (int i=0;i<3;++i) {clock.pump();a.match->tick();b.match->tick();}
  clock.pump();
  CHECK(a.phase()=="matched" && b.phase()=="matched");
  aw->open=false;aw->on.close(1006,"lost",true);clock.pump();
  const std::string queue="wss://rooms-staging.yougame.co/match?ticket=";
  const std::string room="wss://rooms-staging.yougame.co/room/abcdef?ticket=";
  const auto first=guestTicket(",\"attempt\":1"),second=guestTicket(",\"attempt\":2");
  a.site.socket=queue+first+"&accept=1";
  a.site.upgradeRefusals.emplace_back(401,"Bad or expired ticket");
  a.pass(10);
  CHECK(a.site.posts()==2 && a.site.wires.size()==3 && a.site.wires.back()->url==room+first);
  CHECK(!a.site.wires.back()->open && a.phase()=="matched");
  a.pass(249);CHECK(a.site.posts()==2);
  a.pass(1); // The site hands back the refused ticket. Don't open it again.
  CHECK(a.site.posts()==3 && a.site.wires.size()==3);
  a.site.socket=queue+second+"&accept=1";
  a.pass(499);CHECK(a.site.posts()==3);
  a.pass(1);
  CHECK(a.site.posts()==4 && a.site.wires.size()==4 && a.site.wires.back()->url==room+second);
  CHECK(a.site.signedConnects==1 && !a.site.wires.back()->withHeaders && a.phase()=="matched");
  CHECK(header(a.site.post(0).headers,"omc-session")==header(a.site.post(3).headers,"omc-session"));
  a.site.wires.back()->message(Object().str("t","welcome").str("me","alice").raw("players",players).text());
  a.pass(21000);CHECK(a.phase()=="matched" && a.site.posts()==4);
  for (const auto& r:a.site.requests) CHECK(r.url.find("/api/multiplayer/ticket")==std::string::npos);
  a.quiet();
  std::puts("guest: fresh room ticket after a drop and a 401, no new search ok");
}
// The host alone: the queue socket opens only as a queue search (accept=1).
void hostOnly() {
  Clock loop;Site site(loop);std::vector<V> said;
  Host host(loop,site,true,[&](const std::string& t){said.push_back(value(t.substr(t.find('{'))));});
  host.wallClock=[]{return int64_t(1800000000);};
  host.agentTest=true;  // an agent's test copy: the route seats nothing on production
  const auto ask=[&](int id,const std::string& type,const std::string& fields){host.line("yg {\"id\":"+std::to_string(id)+",\"type\":\""+type+"\""+fields+"}\n");loop.pump();
    for(const auto& v:said)if(num(v,"re")==id)return v;CHECK(false);return V{};};
  const std::string seed=hexOf(std::string(32,'\x07'));
  CHECK(ask(9,"hello",",\"game\":\"game\",\"version\":\"v1\",\"engine\":\"native\",\"connects\":1").flag("ok")==true);
  const auto a1=ask(1,"omcQueue",",\"profile\":\"toy@0\",\"omc_fingerprint\":\""+std::string(64,'f')+"\"");CHECK(str(a1,"code")=="badRequest" && str(a1,"error").find("session key")!=std::string::npos);  // no key
  const auto a2=ask(2,"omcQueue",",\"profile\":\"toy@0\",\"omc_seed\":\""+seed+"\"");CHECK(str(a2,"error").find("omc_fingerprint")!=std::string::npos);
  CHECK(site.posts()==0);
  const auto a=ask(3,"omcQueue",",\"profile\":\"toy@0\",\"omc_fingerprint\":\""+std::string(64,'f')+"\",\"omc_seed\":\""+seed+"\",\"own_mm\":\"Bad!\"");
  CHECK(a.flag("ok")==true && site.posts()==1 && value(site.post(0).body).get("own_mm")==nullptr && value(site.post(0).body).flag("omc_agent_test")==true);
  const auto* r=a.get("result");CHECK(r);
  const auto ticket=str(*r,"ticket");CHECK(ticket==guestTicket() && r->get("socket")==nullptr && a.get("socket")==nullptr);
  CHECK(unb64(header(site.post(0).headers,"omc-session"))==OmcSession(std::string(32,'\x07')).publicKey());
  CHECK(ask(4,"netOpen",",\"ticket\":\""+ticket+"\"").flag("ok")==false && site.wires.empty());
  CHECK(ask(5,"netOpen",",\"ticket\":\""+ticket+"\",\"accept\":1").flag("ok")==true && site.wires.size()==1 && site.wires[0]->url==site.socket);
  host.end();loop.pump();
  std::puts("guest: host omcQueue and accept-only socket ok");
}
}  // namespace
int main() {
  vectors();flow();queueClock();refusals();badSockets();socketClock();optIn();rejoin();hostOnly();
  std::puts("guest: all ok");
}
