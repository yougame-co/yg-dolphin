// The game's yg_host and its in-process match finder share one Host/Rooms/Links implementation.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// A second client uses yougame.h's existing authenticated local channel, with its own request ids.
// It must never claim the game's stdin/stdout or bridge when the launcher started the game. Only
// this private translation unit suppresses those launcher switches; the environment is untouched.
static char* match_getenv(const char* name) {
  if (!std::strcmp(name,"YOUGAME_STDIO") || !std::strcmp(name,"YOUGAME_BRIDGE") || !std::strcmp(name,"YOUGAME_TOKEN")) return nullptr;
#ifdef _MSC_VER
#pragma warning(suppress : 4996)  // getenv: the pointer is read at once, never kept
#endif
  return std::getenv(name);
}
#define getenv(name) match_getenv(name)
#define YOUGAME_IMPLEMENTATION
#include "yougame.h"
#undef getenv
#define YOUGAME_ONLINE_IMPLEMENTATION
#include "../yougame_online.h"
#include "agent_test.hpp"
#include "host.hpp"
#include "match.hpp"
#include "monocypher-ed25519.h"
#include "test_fault.hpp"
#include "win.hpp"

namespace {
using namespace ygonline;
using Say = void (*)(void*, const char*, size_t);
constexpr int64_t PRIVATE_ID = 0x100000000000LL;
struct Session;
void logOut(const std::string& text);
std::atomic<bool> apiEnabled{false}; // set once a game calls yougame_online_match()
// Started by the app over stdio (yg_host relay): the game's own yougame.h client carries this library's
// requests to the app, so Find uses the app's session and site. Guarded so no line goes out after the
// game's yg_shutdown has detached it.
using ToApp = int (*)(void*, const char*, size_t);
std::mutex relayLock;
ToApp relayOut=nullptr; void* relayTo=nullptr;
bool relayEver=false;   // once relayed, a detached relay never falls back to the library's own client
std::string relayHello; // the result of the app's answer to the game's own hello (it carries netBroker)
bool relayUp() { std::lock_guard lock(relayLock); return relayOut!=nullptr; }
int privateOpen(void*,int,Say,void*);
int privateWrite(void*,const char*,size_t);
void privateClose(void*) {}
void privateHeard(void*,const char*,size_t);
int privateConnects(void*,const char*,size_t);

bool appSaysStaging() {
  const char* value=match_getenv("YOUGAME_STAGING");
  return value && !std::strcmp(value,"1");
}

struct Session {
  Loop loop;
  std::unique_ptr<Platform> platform;
  bool agentRefused=false;
  std::unique_ptr<Host> host;
  std::vector<std::unique_ptr<Host>> retired; // async token answers may still be keeping a refresh safely
  std::unique_ptr<Match> match;
  MatchConfig config, routed;
  const bool appStaging=appSaysStaging();
  bool stagingLogged=false;
  std::atomic<uint64_t> hostRun{1};
  yg_host privateHost{};
  std::promise<void> stopped;
  std::atomic<bool> own{false}, privateOwn{false}, closing{false};
  std::timed_mutex sinks;
  Say gameSay=nullptr, innerSay=nullptr;
  void* gameTo=nullptr; void* innerTo=nullptr;
  bool client=false, connected=false, relayed=false;
  std::deque<std::string> outgoing;

  bool resolveStaging(bool requested) {
    if (appStaging && !requested && !stagingLogged) {
      stagingLogged=true;
      platform->log("YouGame online: the YouGame app runs on staging; using staging");
    }
    return appStaging || requested;
  }
  MatchConfig readConfig(const std::string& options) {
    auto active=MatchConfig::read(options,config);
    active.staging=resolveStaging(active.staging);
    return active;
  }
  void tell(const std::string& text,bool inner) {
    std::lock_guard lock(sinks);
    const auto say=inner?innerSay:gameSay;
    if (!closing && say) say(inner?innerTo:gameTo,text.data(),text.size());
  }
  void said(const std::string& text) {
    const auto at=text.find('{'); const auto value=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (value) {
      if (auto re=value->integer("re",PRIVATE_ID,9007199254740991LL)) {
        auto v=*value;
        for (auto& [k,item]:v.object) if (k=="re") item.number=double(*re-PRIVATE_ID);
        const auto line="yg "+dump(v)+"\n";
        if (!match || !match->line(line)) tell(line,true);
        return;
      }
      if (value->get("push")) {
        const bool consumed=apiEnabled && match && match->line(text,relayed?Match::Broker::Local:Match::Broker::Current);
        tell(text,true);
        if (consumed) return;
      }
    }
    tell(text,false);
  }
  void makeHost(const MatchConfig& active) {
    routed=active;
    const auto run=hostRun.load();
    const char* launched=match_getenv("YOUGAME_GAME");
    host=std::make_unique<Host>(loop,*platform,active.staging,[this,run](const std::string& text){
      if (run==hostRun) return said(text);
      // An old sign-in's reply may still belong to the game's ordinary calls. Its connections
      // are already closed; their late pushes and the match finder's old replies stay private.
      const auto at=text.find('{'); const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
      if (v && v->integer("re",1,PRIVATE_ID-1)) tell(text,false);
    }, (launched && *launched) || relayUp());
    host->agentTest=active.agentTest;
  }
  void learn(const json::Value& game,const char* slug) {
    if (config.slug.empty()) routed.slug=config.slug=game.str(slug).value_or("");
    if (config.version.empty()) routed.version=config.version=game.str("version").value_or("");
    match->configure(config);
  }
  void route(const MatchConfig& active) {
    bool gameOpen; { std::lock_guard lock(sinks); gameOpen=gameSay!=nullptr; }
    if (active.staging!=routed.staging || (!gameOpen && (active.slug!=routed.slug || active.version!=routed.version))) {
      match->cancel(); match->disconnected(); outgoing.clear();
      if (client) { yg_shutdown(); client=false; }
      ++hostRun; own=privateOwn=false; connected=false;
      { std::lock_guard lock(sinks); innerSay=nullptr; }
      auto* old=host.get(); retired.push_back(std::move(host));
      old->end([this,old]{loop.post([this,old]{
        retired.erase(std::remove_if(retired.begin(),retired.end(),[old](const auto& h){return h.get()==old;}),retired.end());
      });});
      makeHost(active);
    }
  }
  // A guest search's lines (Match::guest) go to the in-process host whether or not an app is there: the app's channel
  // knows no omcQueue, and the search's session key never leaves this process. Its ids are offset as the private client's.
  void localLine(const std::string& line) {
    const auto at=line.find('{'); auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(line.substr(at));
    if (!v) return;
    const bool receipt=v->str("type")=="matchReceipt";
    if (receipt && relayed && !closing && !match->guest()) return outgoing.push_back(line); // app owns stdio
    for (auto& [k,item]:v->object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
    auto text="yg "+dump(*v)+"\n";
    // A final receipt can be the last task before close. Queue it durably on
    // this loop turn, even when the private client never gets another pump.
    if (receipt) return host->line(text);
    for (auto& [k,item]:v->object) if (k=="omc_seed") crypto_wipe(item.string.data(),item.string.size());
    loop.post([this,run=hostRun.load(),text=std::move(text)]() mutable { if (run==hostRun) host->line(text); crypto_wipe(text.data(),text.size()); });
  }
  void initClient(const MatchConfig& active,bool guest=false) {
    route(active);
    if (client) return;
    // An agent test seat not pointed at staging stays offline: no app channel or relay either, since a production
    // app would make its connections there (StagingOnly only covers this library's own).
    if (active.agentTest && !active.staging) { if (!agentRefused) agentRefused=true, logOut("YouGame online: agent test seat must use staging"); return; }
    if (guest) return;  // a guest search talks to the in-process host only (localLine)
    if (relayUp()) { relayed=true; return; } // the game's own client reaches the app: no client of ours
    yg_config c{};
    c.game_slug=active.slug.c_str(); c.game_version=active.version.c_str(); c.staging=active.staging;
    c.host=&privateHost;
    // Platform lines reach this client as log pushes too; logOut already wrote them once.
    c.log=[](void*,int,const char* text){ if (text && std::strncmp(text,"YouGame online: ",16)) logOut(text); };
    client=yg_init(&c)==0;
  }
  void pump() {
    if (closing) return;
    if (client) {
      yg_update();
      const bool up=yg_connected()!=0;
      if (connected && !up) { outgoing.clear(); match->disconnected(); privateOwn=false; }
      connected=up;
      if (up) {
        while (!outgoing.empty()) {
          const auto line=std::move(outgoing.front()); outgoing.pop_front();
          if (yg_write_line(line.data(),line.size())!=0) { match->disconnected(); outgoing.clear(); break; }
        }
      }
    }
    if (relayed && !closing) {
      std::lock_guard lock(relayLock);
      if (!relayOut) { relayed=false; outgoing.clear(); match->disconnected(); }
      while (relayOut && !outgoing.empty()) {
        // The library's ids are offset into their own range, as on the private client, so their answers stay ours.
        const auto line=std::move(outgoing.front()); outgoing.pop_front();
        const auto at=line.find('{'); auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(line.substr(at));
        if (!v) continue;
        if (v->str("type")=="hello") {
          // Never sent: the page takes a hello as the game starting over (its Teams, Friends and run reset).
          // The game's own hello was answered already; the match reads that answer. None yet: a retry asks again.
          const auto id=v->integer("id",1,9007199254740991LL);
          if (id && !relayHello.empty()) match->line("yg {\"re\":"+std::to_string(*id)+",\"ok\":true,\"result\":"+relayHello+"}\n");
          continue;
        }
        for (auto& [k,item]:v->object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
        const auto text="yg "+dump(*v);
        if (relayOut(relayTo,text.data(),text.size())!=0) { outgoing.clear(); match->disconnected(); break; }
      }
    }
    if (match) match->tick();
    loop.after(client || relayed || apiEnabled?10:100,[this]{pump();}); // idle until a game uses the match API
  }
};
std::mutex sessions;
std::atomic<bool> shuttingDown{false};
std::string replayBase; // under sessions, before ensure() starts the worker
// Kept until yg_host.close, or process exit when the match API is used on its own. Never destroy a
// joinable thread from a static destructor in a game that didn't call yg_shutdown.
std::shared_ptr<Session>* current=new std::shared_ptr<Session>;

// A game that only uses the match API has no channel for the library's log: YOUGAME_ONLINE_LOG=stderr
// (or a file path to append to) shows it. The log never holds a token, code, ticket or address.
void logOut(const std::string& text) {
  // Leaked like `current`: the session thread may still log after static destructors run.
  static const std::string& where=*new std::string([]{ const char* w=match_getenv("YOUGAME_ONLINE_LOG"); return std::string(w?w:""); }());
  if (where.empty()) return;
  static std::mutex& m=*new std::mutex; std::lock_guard lock(m);
  if (where=="stderr") { std::fprintf(stderr,"yougame: %s\n",text.c_str()); return; }
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
  if (FILE* f=std::fopen(where.c_str(),"ab")) { std::fprintf(f,"yougame: %s\n",text.c_str()); std::fclose(f); }
}
std::shared_ptr<Session> get() { std::lock_guard lock(sessions); return *current; }
void configureAgentSeat(Loop& loop, std::unique_ptr<Platform>& platform, MatchConfig& config) {
  const auto marked=[](const char* name) {
    const char* value=match_getenv(name);
    return value && !std::strcmp(value,"1");
  };
  config.agentTest=marked("YOUGAME_AGENT_TEST");
  if (!config.agentTest && !marked("YOUGAME_AGENT_COPY")) return;
  if (const char* pool=match_getenv("OMC_TEST_POOL_FAULT"); pool && *pool)
    testfault::applyPool(platform,loop,pool);
  if (const char* drop=match_getenv("OMC_TEST_DROP_PEER"); drop && *drop) {
    if (!std::strcmp(drop,"1")) {
      config.peerFault=MatchConfig::PeerFault::Drop;
      platform->log("OMC_FAULT drop-peer 1 active");
    } else if (!std::strcmp(drop,"2")) {
      config.peerFault=MatchConfig::PeerFault::Silent;
      platform->log("OMC_FAULT drop-peer 2 active");
    } else platform->log("OMC_FAULT drop-peer ignored");
  }
  // Keep the existing production guard outermost, ahead of even a simulated 503.
  if (config.agentTest) platform=std::make_unique<StagingOnly>(std::move(platform));
}
std::shared_ptr<Session> ensure(int staging=-1,const std::string& options="") {
  std::lock_guard lock(sessions);
  if (shuttingDown) return {};
  if (*current) return *current;
  auto s=std::make_shared<Session>();
  s->platform=makePlatform(s->loop,[weak=std::weak_ptr<Session>(s)](const std::string& text){
    logOut(text);
    if (auto p=weak.lock()) p->said("yg {\"push\":"+Object().str("type","log").str("text",text).text()+"}\n");
  });
  if (!s->platform) return {};
  configureAgentSeat(s->loop,s->platform,s->config);
  s->platform->replayBase=replayBase;
  // An omitted file setting inherits the app's choice without logging an override.
  s->config.staging=s->appStaging;
  s->config=s->readConfig(s->platform->nativeConfig());
  if (s->config.dataDir.empty()) if (const char* d=match_getenv("OMC_DATA_DIR")) s->config.dataDir=d;
  // The app names the listing it started, but the file's slug wins.
  if (s->config.slug.empty()) if (const char* g=match_getenv("YOUGAME_GAME"); g && *g && std::strlen(g)<=128) s->config.slug=g;
  if (staging>=0) s->config.staging=s->resolveStaging(staging!=0);
  const auto active=s->readConfig(options);
  s->privateHost={s.get(),privateOpen,privateWrite,privateClose,privateHeard,privateConnects,nullptr};
  s->makeHost(active);
  s->match=std::make_unique<Match>(s->loop,*s->platform,s->config,[p=s.get()](const std::string& text){
    p->outgoing.push_back(text);
    return true;
  });
  s->match->localSend=[p=s.get()](const std::string& text){ p->localLine(text); return true; };
  // Journal notices on the loop itself. The SDK's outgoing queue may not get
  // another pump between a driver's final receipt and an orderly close.
  s->match->onResult=[p=s.get()](const std::string& bytes){ p->host->replayResult(bytes); };
  s->match->onOver=[p=s.get()]{ p->host->matchOver(); };
  // The worker owns its lifetime. A filesystem call (including one already
  // running at close) cannot be interrupted by a timer on this same loop.
  std::thread([s] {
    try {
      s->loop.after(10,[p=s.get()]{p->pump();});
      s->loop.run();
    } catch (...) { s->loop.stop(); }
    if (s->client) { yg_shutdown(); s->client=false; }
    s->loop.clear();
    // A concurrent snapshot caller may still own the Session and Match.
    s->retired.clear();
    s->host.reset();
    s->platform.reset();
    {
      std::lock_guard lock(sessions);
      if (*current == s) current->reset(); // unexpected loop failure before close
      shuttingDown=false;
    }
    s->stopped.set_value();
  }).detach();
  *current=s; return s;
}
int privateOpen(void* ctx,int,Say say,void* to) {
  auto* s=static_cast<Session*>(ctx);
  std::lock_guard lock(s->sinks); s->innerSay=say; s->innerTo=to; return !s->closing;
}
int privateWrite(void* ctx,const char* line,size_t len) {
  auto* s=static_cast<Session*>(ctx);
  if (s->closing) return 0;
  const std::string text(line,len); const auto at=text.find('{');
  auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
  if (!v) return 0;
  for (auto& [k,item]:v->object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
  s->loop.post([s,run=s->hostRun.load(),text="yg "+dump(*v)+"\n"]{if (run==s->hostRun) s->host->line(text);}); return 1;
}
void privateHeard(void* ctx,const char* line,size_t len) {
  auto* s=static_cast<Session*>(ctx); const std::string text(line,len);
  if (Host::leaves(text)==1) s->privateOwn=true;
  s->loop.post([s,text,run=s->hostRun.load()]{if (run!=s->hostRun) return; if (Host::concerns(text)) s->host->heard(text); s->match->line(text,Match::Broker::App);});
}
bool localRequest(const char* line,size_t len,bool own) {
  const std::string text(line,len); const auto at=text.find('{');
  const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
  const auto t=v?v->str("type").value_or(""):"";
  return t=="matchReceipt" || (own && (t.rfind("net",0)==0 || t.rfind("direct",0)==0));
}
int privateConnects(void* ctx,const char* line,size_t len) { return localRequest(line,len,static_cast<Session*>(ctx)->privateOwn); }
int open(void*,int staging,Say say,void* to) {
  try { auto s=ensure(staging); if (!s || s->closing) return 0;
    { std::lock_guard lock(s->sinks); s->gameSay=say; s->gameTo=to; }
    if (staging<0) return 1; // keep the current route, including any find override
    s->loop.post([s,staging]{
      s->config.staging=s->resolveStaging(staging!=0);
      auto active=s->routed; active.staging=s->config.staging;
      s->route(active); s->match->configure(s->config);
    });
    return 1;
  } catch (...) { return 0; }
}
int write(void*,const char* line,size_t len) {
  try { auto s=get(); if (!s || s->closing) return 0; s->loop.post([s,text=std::string(line,len)]{
    const auto at=text.find('{'); const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (v && v->str("type")=="hello") s->learn(*v,"game");
    s->host->line(text);
  }); return 1; } catch (...) { return 0; }
}
void close(void*) {
  std::shared_ptr<Session> s;
  { std::lock_guard lock(sessions); s=std::move(*current); if (s) shuttingDown=true; }
  if (!s) return;
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
  s->closing=true;
  // Detach the game's callback before its SDK can go away. The private
  // client and all pending operations remain owned by the worker.
  try {
    auto stopped=s->stopped.get_future();
    s->loop.post([p=s.get()] {
      try {
        p->loop.after(3000,[p]{p->loop.stop();});
        // The SDK discards its stdio outbox on exit. Give any result still
        // waiting for a pump to our journal while the original site is active.
        if (p->relayed) {
          p->relayed=false;
          for (const auto& line:p->outgoing) {
            const auto at=line.find('{');
            if (at==std::string::npos) continue;
            const auto v=json::parseLoose(line.substr(at));
            if (v && v->str("type")=="matchReceipt") p->localLine(line);
          }
        }
        if (!p->match->finishLink(true)) p->match->cancel();
        p->host->end([p]{p->loop.stop();});
      } catch (...) { p->loop.stop(); }
    });
    std::unique_lock lock(s->sinks, std::defer_lock);
    if (lock.try_lock_until(deadline)) {
      s->gameSay=nullptr;
      lock.unlock();
    }
    stopped.wait_until(deadline);
  } catch (...) { s->loop.stop(); }
}
void heard(void*,const char* line,size_t len) {
  try {
    const std::string text(line,len);
    const auto at=text.find('{');
    auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (!v) return;
    const auto* push=v->get("push");
    const auto* result=v->get("result");
    const bool hello=result && v->flag("ok")==true && v->integer("re",1,PRIVATE_ID-1) && result->get("netBroker");
    const bool join=push && push->str("type")=="join" && !push->str("room").value_or("").empty();
    const auto room=hello?result->str("room").value_or(""):"";
    bool app;
    {
      std::lock_guard lock(relayLock);
      if (relayEver && !relayOut) return;
      app=relayOut!=nullptr;
      const auto* arrived=push && push->str("type")=="playerArrived"?push->get("result"):nullptr;
      if (app && hello) relayHello=dump(*result);
      else if (app && arrived && arrived->get("netBroker")) relayHello=dump(*arrived);
    }
    // An accepted app invitation may be the first use of the API. Never start a
    // worker for an ordinary hello, a game without the API, or an unrelated room reply.
    auto s=get();
    if (!s && app && apiEnabled && (join || !room.empty())) s=ensure();
    if (!s || s->closing) return;
    if (!app && Host::leaves(text)==1) s->own=true;
    s->loop.post([s,text,app,join,room,v=std::move(*v)]() mutable {
      if (s->closing || (app && !relayUp())) return;
      const auto* r=v.get("result");
      if (const auto* g=r?r->get("game"):nullptr; g && (s->config.slug.empty() || s->config.version.empty()))
        s->learn(*g,"slug");
      if (!app && Host::concerns(text)) s->host->heard(text);
      if (!apiEnabled) return;
      if (app) {
        if (auto re=v.integer("re",PRIVATE_ID,9007199254740991LL)) {
          if (!s->relayed) return;
          for (auto& [k,item]:v.object) if (k=="re") item.number=double(*re-PRIVATE_ID);
          s->match->line("yg "+dump(v)+"\n");
          return;
        }
      }
      // A fresh join push is explicit. Never replay the launch invitation from
      // the cached hello when a later Find asks the broker for its capabilities.
      const bool requested=!app && r && v.flag("ok")==true &&
        s->match->requestedHello(v.integer("re",1,PRIVATE_ID-1).value_or(0));
      const auto invite=requested?r->str("room").value_or(""):room;
      if (join || (!invite.empty() && s->match->claimHelloRoom())) {
        const auto target=s->config.roomTarget(join?*v.get("push"):*r);
        auto active=s->readConfig(target);
        if (active.validCounts()) s->initClient(active);
        if (join) s->match->line(text);
        else s->match->find("room",target,std::move(active));
      } else if (const auto* p=v.get("push"); p && ((app && s->relayed) || p->str("type")=="roomPreparing"))
        s->match->line(text,Match::Broker::App);
    });
  } catch (...) {}
}
int connects(void*,const char* line,size_t len) { const auto s=get(); return s && localRequest(line,len,s->own); }
int relay(void*,int,ToApp toApp,void* to) {
  // Stdio has no host.close callback. Run the same bounded FIFO shutdown
  // before detaching, without taking relayLock while waiting for the worker.
  if (!toApp) close(nullptr);
  { std::lock_guard lock(relayLock); relayOut=toApp; relayTo=toApp?to:nullptr;
    if (toApp) { relayEver=true; relayHello.clear(); }
  }
  if (toApp) if (auto s=get()) s->loop.post([s] { s->host->appStarted(); });
  return 1;
}
bool knownMode(const std::string& m) {
  return m==YG_MATCH_MODE_QUEUE || m==YG_MATCH_MODE_FRIEND || m==YG_MATCH_MODE_ROOM || m==YG_MATCH_MODE_INVITE;
}
void find(const char* mode,const char* target) {
  try { const std::string options=target?target:"{}"; auto s=ensure(-1,options); if (!s || s->closing) return;
    s->match->resetSnapshot();
    // An unknown mode is the game's own mistake: refuse it here, before any sign-in or connection
    // starts. Match::find then reports FAILED and logs the mode's name.
    const std::string m=mode?mode:"";
    const bool known=knownMode(m);
    s->loop.post([s,mode=m,options,known]{
      auto active=s->readConfig(options);
      if (known && active.validCounts()) s->initClient(active,mode=="queue" && active.guest);
      s->match->find(mode,options,std::move(active));
    });
  } catch (...) {}
}
void cancel() { try { auto s=get(); if (s && !s->closing) { s->match->resetSnapshot(); s->loop.post([s]{s->match->cancel();}); } } catch (...) {} }
void hold(int paused) { try { auto s=get(); if (s && !s->closing) s->loop.post([s,paused]{s->match->hold(paused!=0);}); } catch (...) {} }
void matchOver() { try { auto s=get(); if (s && !s->closing) s->loop.post([s]{s->match->over(s->closing);}); } catch (...) {} }
int take(void* buf,size_t cap) { try { auto s=get(); return s?s->match->take(buf,cap):0; } catch (...) { return -1; } }
int link(void* out) { try { auto s=get(); return s?s->match->link(out):0; } catch (...) { return 0; } }
int status(char* buf,size_t cap) {
  try { auto s=get(); if (s) return s->match->status(buf,cap);
    constexpr char idle[]="{\"phase\":\"idle\",\"text\":\"\"}";
    if (!buf || cap<sizeof idle) return -int(sizeof idle);
    std::memcpy(buf,idle,sizeof idle); return int(sizeof idle-1);
  } catch (...) { return -1; }
}
void receipt(const void* bytes,size_t len) {
  try { auto s=get(); if (s && !s->closing && bytes && len && len<=32768) s->loop.post([s,b=std::string(static_cast<const char*>(bytes),len)]{s->match->receipt(b);}); } catch (...) {}
}
// Version 2: status as plain text, and the link with its ticket in one event.
void copyText(char* out,size_t cap,const std::string& in) {
  size_t n=std::min(in.size(),cap-1);
  while (n && n<in.size() && (static_cast<unsigned char>(in[n])&0xC0)==0x80) --n; // whole UTF-8 characters
  std::memcpy(out,in.data(),n); out[n]=0;
}
int next(yg_match_event* ev,void* linkOut) {
  if (!ev) return YG_MATCH_NOTHING;
  try {
    crypto_wipe(ev->ticket,sizeof ev->ticket); ev->ticket_len=0;
    ev->kind=YG_MATCH_NOTHING; ev->phase[0]=0; ev->text[0]=0;
    auto s=get();
    if (!s) { copyText(ev->phase,sizeof ev->phase,"idle"); return YG_MATCH_NOTHING; }
    std::string phase,text,ticket;
    const int kind=s->match->next(phase,text,linkOut,ticket,sizeof ev->ticket);
    copyText(ev->phase,sizeof ev->phase,phase); copyText(ev->text,sizeof ev->text,text);
    if (kind==YG_MATCH_READY) { std::memcpy(ev->ticket,ticket.data(),ticket.size()); ev->ticket_len=ticket.size(); crypto_wipe(&ticket[0],ticket.size()); }
    return ev->kind=kind;
  } catch (...) { return YG_MATCH_NOTHING; }
}
const yg_host HOST={nullptr,open,write,close,heard,connects,relay};
const yg_match_api MATCH={find,cancel,take,link,status,receipt,matchOver,next,hold};
}
#ifdef _WIN32
#define YG_EXPORT __declspec(dllexport)
#else
#define YG_EXPORT __attribute__((visibility("default")))
#endif
extern "C" YG_EXPORT int yougame_online_staging(int requested) {
  if (appSaysStaging()) return 1;
  if (requested>=0) return requested!=0;
  try { return ygonline::MatchConfig::read(readNativeConfig(),{}).staging; }
  catch (...) { return 0; }
}
extern "C" YG_EXPORT void yougame_online_replay_root(const char* path) {
  try {
    std::lock_guard lock(sessions);
    if (!*current && !shuttingDown) replayBase=path?path:"";
  } catch (...) {}
}
extern "C" YG_EXPORT const yg_host* yougame_online_host(int version) { return version>=1 && version<=3?&HOST:nullptr; }
// A shared library's marker that Find waits for the app to name the game (match.cpp logs the same token).
extern "C" YG_EXPORT const char yougame_online_find_waits_for_app[]="yougame_online_find_waits_for_app";
extern "C" YG_EXPORT const yg_match_api* yougame_online_match(int version) { if (version<1 || version>3) return nullptr; apiEnabled=true; return &MATCH; }
