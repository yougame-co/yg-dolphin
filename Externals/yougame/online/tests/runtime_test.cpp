// Exercise the real private-client adapter without opening any IPC/network endpoint. The header
// is initialized with an empty slug (no transport/thread), then a fake established channel drains
// its real outbox. The flow fixtures provide the fake site and sockets.
#define main match_flow_fixture_main
#include "match_test.cpp"
#undef main
#include "../src/online.cpp"

namespace {
std::string nativeFile="{}";
int stagingLogs=0;
struct RuntimeSite:Site {
  using Site::Site;
  std::string nativeConfig() override { return readNativeConfig(); }
  void log(const std::string& text) override {
    if (text=="YouGame online: the YouGame app runs on staging; using staging") ++stagingLogs;
    Site::log(text);
  }
};
}
std::string readNativeConfig() { return nativeFile; }
std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop&,std::function<void(const std::string&)>) {
  return std::make_unique<RuntimeSite>("alice");
}
namespace {
struct DelayedSite:Site {
  using Site::Site;
  std::string path;
  std::vector<std::pair<HttpRequest,std::function<void(HttpReply)>>> waiting;
  void http(HttpRequest r,std::function<void(HttpReply)> done) override {
    if(!path.empty() && r.url.find(path)!=std::string::npos) {waiting.emplace_back(std::move(r),std::move(done));return;}
    Site::http(std::move(r),std::move(done));
  }
  void flush() {path.clear();auto batch=std::move(waiting);waiting.clear();for(auto& [r,done]:batch)http(std::move(r),std::move(done));}
};
std::shared_ptr<Session> fixture(MatchConfig cfg={},std::unique_ptr<Platform> platform={}) {
  auto s=std::make_shared<Session>();s->platform=platform?std::move(platform):std::make_unique<Site>("alice");s->config=cfg;s->makeHost(cfg);
  s->match=std::make_unique<Match>(s->loop,*s->platform,cfg,[p=s.get()](const std::string& line){p->outgoing.push_back(line);return true;});
  s->match->localSend=[p=s.get()](const std::string& text){p->localLine(text);return true;};
  s->privateHost={s.get(),privateOpen,privateWrite,privateClose,privateHeard,privateConnects,nullptr};
  *current=s;return s;
}
void gameSay(void*,const char*,size_t) {}
void appStaging() {
  const auto env=[](const char* name,const char* value) {
#ifdef _WIN32
    assert(_putenv_s(name,value)==0);
#else
    assert((*value?setenv(name,value,1):unsetenv(name))==0);
#endif
  };
  const auto host=[&](const char* app,int argument,bool expected,int logs) {
    env("YOUGAME_STAGING",app);
    stagingLogs=0;
    assert(yougame_online_staging(argument)==int(expected));
    assert(!get() && stagingLogs==0);
    auto s=ensure(argument);
    assert(s && s->config.staging==expected && s->routed.staging==expected);
    assert(open(nullptr,argument,gameSay,nullptr)==1); // applies the argument again on the loop
    close(nullptr);
    assert(!shuttingDown && s->config.staging==expected && s->routed.staging==expected && stagingLogs==logs);
  };
  host("",-1,false,0);
  nativeFile=R"({"staging":true})";
  host("",-1,true,0);
  host("",0,false,0);
  nativeFile=R"({"staging":false})";
  host("",-1,false,0);
  host("1",-1,true,1);
  host("",1,true,0);
  nativeFile="{}";
  host("",0,false,0);
  host("",1,true,0);
  host("01",0,false,0);
  host("1",0,true,1);
  host("1",1,true,0);

  env("YOUGAME_STAGING","1");
  stagingLogs=0;
  nativeFile=R"({"staging":false})";
  auto s=ensure();
  assert(s && s->config.staging && s->routed.staging && stagingLogs==1);
  close(nullptr);
  nativeFile="{}";

  // A host can attach after a find target has already chosen a different site.
  env("YOUGAME_STAGING","");
  s=ensure(-1,R"({"staging":true})");
  assert(s && !s->config.staging && s->routed.staging);
  assert(open(nullptr,-1,gameSay,nullptr)==1);
  close(nullptr);
  assert(!s->config.staging && s->routed.staging);

  env("YOUGAME_STAGING","1");
  // Test both the first host route and a subsequent search through the real agent-seat check.
  env("YOUGAME_AGENT_TEST","1");
  stagingLogs=0;
  const char* target=R"({"staging":false})";
  s=ensure(-1,target);
  assert(s && s->config.agentTest && s->routed.staging && stagingLogs==1);
  assert(relay(nullptr,0,[](void*,const char*,size_t){return 0;},nullptr)==1);
  find("queue",target);
  std::promise<void> checked;
  s->loop.post([&]{
    char text[1024];
    assert(s->relayed && s->routed.staging && stagingLogs==1);
    assert(status(text,sizeof text)>0 && str(value(text),"phase")=="queue");
    checked.set_value();
  });
  assert(checked.get_future().wait_for(std::chrono::seconds(3))==std::future_status::ready);
  relay(nullptr,0,nullptr,nullptr);
}
void retiredCallbacks() {
  MatchConfig cfg;cfg.slug="game";cfg.staging=true;
  auto platform=std::make_unique<DelayedSite>("alice");auto* site=platform.get();
  site->secrets["https://staging.yougame.co/game"]=R"({"refresh":"fixture","client":"fixture","id":"u-alice","name":"alice"})";
  auto s=fixture(cfg,std::move(platform));
  const std::string hello="yg {\"id\":1,\"type\":\"hello\",\"game\":\"game\"}";
  s->host->line(hello);site->path="/oauth/token";
  s->host->line("yg {\"id\":2,\"type\":\"mpTicket\"}");assert(site->waiting.size()==1);
  auto active=cfg;active.staging=false;s->route(active);s->loop.turn();assert(s->retired.size()==1);
  site->flush();s->loop.turn();assert(s->retired.empty()); // prune only after the spent refresh is saved
  s->host->line(hello);site->path="/oauth/game-client";
  s->host->line("yg {\"id\":3,\"type\":\"signIn\"}");assert(site->waiting.size()==1);
  s->route(cfg);s->loop.turn();assert(s->retired.empty());
  const auto before=site->requests.size();site->flush();assert(site->requests.size()==before+1); // no device request from the dead Host
  // A durable receipt request can outlive a retired Host too.
  site->path="/api/results/receipts";
  s->host->line("yg {\"id\":5,\"type\":\"matchReceipt\",\"receipt\":\"00\"}");
  assert(site->waiting.size()==1);
  s->match->receipt("final");
  assert(site->waiting.size()==2 && site->waiting.back().first.body=="final"); // no SDK pump
  auto changed=s->routed;changed.staging=!changed.staging;s->route(changed);s->loop.turn();
  assert(s->retired.empty());site->flush();
  *current={};s->loop.clear();
  Clock clock;Site fake("alice");auto h=std::make_unique<Host>(clock,fake,true,[](const std::string&){});
  h->line(hello);h->line("yg {\"id\":4,\"type\":\"signIn\"}");h->end();h.reset();
  const auto requests=fake.requests.size();clock.at+=6000;clock.pump();assert(fake.requests.size()==requests);
}
void routing() {
  auto s=fixture();auto* original=s->host.get();
  const std::string receipt="yg {\"id\":7,\"type\":\"matchReceipt\",\"receipt\":\"00\"}";
  assert(!s->own && !s->privateOwn);
  assert(connects(nullptr,receipt.data(),receipt.size())==1);
  assert(privateConnects(s.get(),receipt.data(),receipt.size())==1);
  auto& site=static_cast<Site&>(*s->platform);
  site.secrets["https://yougame.co/game"]=R"({"refresh":"fixture","client":"fixture","id":"u-alice","name":"alice"})";
  std::vector<std::string> replies;
  assert(open(nullptr,0,[](void* to,const char* p,size_t n){static_cast<std::vector<std::string>*>(to)->emplace_back(p,n);},&replies)==1);
  const std::string hello="yg {\"id\":1,\"type\":\"hello\",\"game\":\"game\",\"version\":\"v1\"}\n";
  assert(write(nullptr,hello.data(),hello.size())==1);s->loop.turn();
  assert(s->routed.slug=="game" && s->routed.version=="v1");
  assert(value(replies.back().substr(3)).get("result")->flag("signedIn")==true);
  const auto ticket=b64(Object().str("p","alice").str("g","game").str("m","default").str("q","casual").num("k",2).num("exp",s->loop.now()/1000+600).text())+".fixture";
  s->host->heard("yg "+Object().raw("result",Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",ticket).text()).text());
  s->host->line("yg "+Object().num("id",2).str("type","netOpen").str("ticket",ticket).text());
  s->loop.turn();assert(site.wires.size()==1 && site.wires[0]->open);
  // A changed find route cannot retire the open game's Host, sign-in or connections.
  auto active=s->config;active.slug="other";active.version="v2";s->route(active);
  assert(s->host.get()==original && s->retired.empty());
  assert(site.wires[0]->open);
  s->host->line(hello);assert(value(replies.back().substr(3)).get("result")->flag("signedIn")==true);
  s->route(s->config);assert(s->host.get()==original);
  s->config.slug.clear();s->config.version.clear();
  const std::string result="yg {\"re\":3,\"ok\":true,\"result\":{\"game\":{\"slug\":\"game\",\"version\":\"v1\"}}}";
  heard(nullptr,result.data(),result.size());s->loop.turn();
  assert(s->routed.slug=="game" && s->routed.version=="v1");
  // open(staging) must change a session that the match API already created.
  assert(open(nullptr,1,gameSay,nullptr)==1);s->loop.turn();
  assert(s->routed.staging && s->config.staging && s->host.get()!=original);
  s->loop.turn();assert(s->retired.empty());
  for(const auto& w:site.wires)assert(!w->open);
  *current={};s->loop.clear();
}
void snapshotsAndInvites() {
  MatchConfig cfg;cfg.slug="game";auto s=fixture(cfg);s->client=true;apiEnabled=true;
  s->match->find("invalid","{}");char bytes[4096];assert(take(bytes,sizeof bytes)==-1);
  find("queue","{}");assert(take(bytes,sizeof bytes)==0); // no loop turn yet
  s->loop.turn();
  MatchTest::ready(*s->match);cancel();assert(take(bytes,sizeof bytes)==0);
  MatchLinkCalls calls{};assert(link(&calls)==0);s->loop.turn();
  s->match->find("queue","{}");const auto id=num(value(s->outgoing.back().substr(3)),"id");
  const auto before=s->outgoing.size();
  MatchTest::ready(*s->match);
  const std::string foreign="yg {\"re\":27,\"ok\":true,\"result\":{\"room\":\"abcdef\"}}";
  heard(nullptr,foreign.data(),foreign.size());s->loop.turn();assert(s->outgoing.size()==before);
  assert(take(bytes,sizeof bytes)==96); // game's room reply did not cancel a live ticket
  const auto ours="yg "+Object().num("re",id).flag("ok",true).raw("result","{\"room\":\"abcdef\"}").text();
  heard(nullptr,ours.data(),ours.size());s->loop.turn();assert(s->outgoing.size()>before);
  const auto joined=s->outgoing.size();
  const std::string push="yg {\"push\":{\"type\":\"join\",\"room\":\"ghijkl\"}}";
  heard(nullptr,push.data(),push.size());s->loop.turn();assert(s->outgoing.size()>joined);
  s->client=false;*current={};s->loop.clear();
}
// An unknown mode is refused before the client starts (no sign-in, no connection) and fails at once.
void unknownMode() {
  MatchConfig cfg;cfg.slug="game";auto s=fixture(cfg);apiEnabled=true;
  find("1v1","{}");s->loop.turn();assert(!s->client);
  yg_match_event ev{};char out[64];
  assert(next(&ev,out)==YG_MATCH_FAILED && std::string(ev.text).find("queue")!=std::string::npos);
  find("queue",R"({"seats":0})"); s->loop.turn();
  assert(!s->client && s->outgoing.empty() && next(&ev,out)==YG_MATCH_FAILED);
  // The known modes would start the real client (yg_init's thread, the app's local channel), so
  // check the gate itself rather than a live start.
  assert(knownMode(YG_MATCH_MODE_QUEUE) && knownMode(YG_MATCH_MODE_FRIEND) && knownMode(YG_MATCH_MODE_ROOM));
  assert(knownMode(YG_MATCH_MODE_INVITE) && !knownMode("1v1") && !knownMode("") && !knownMode("Queue"));
  *current={};s->loop.clear();
}
void appInvite(bool launchRoom) {
  MatchConfig cfg; cfg.slug="game";
  cfg=MatchConfig::read(R"({"modes":[{"id":"unranked","players":2},{"id":"trio","players":3}]})",cfg);
  auto s=fixture(cfg); apiEnabled=true;
  std::vector<std::string> lines;
  relay(nullptr,0,[](void* out,const char* data,size_t len) {
    static_cast<std::vector<std::string>*>(out)->emplace_back(data,len); return 0;
  },&lines);
  const std::string hello=launchRoom ?
    R"(yg {"re":1,"ok":true,"result":{"netBroker":{"mode":"internet"},"app":true,"room":"abcdef"}})" :
    R"(yg {"re":1,"ok":true,"result":{"netBroker":{"mode":"internet"},"app":true}})";
  const std::string join=R"(yg {"push":{"type":"join","room":"abcdef","inviteMode":"trio","players":3}})";
  heard(nullptr,hello.data(),hello.size());
  if (!launchRoom) heard(nullptr,join.data(),join.size());
  s->loop.turn(); s->pump();
  assert(s->relayed && !s->client && lines.size()==1);
  const auto request=value(lines.front().substr(3));
  assert(str(request,"type")=="mpFriendRoom" && str(request,"room")=="abcdef");
  assert(num(request,"players")==(launchRoom?2:3));
  s->match->cancel();
  heard(nullptr,hello.data(),hello.size()); s->loop.turn(); s->pump();
  assert(lines.size()==1); // cached hello never resurrects a cancelled invitation
  heard(nullptr,join.data(),join.size()); s->loop.turn(); s->pump();
  assert(lines.size()==2); // a new explicit join still works
  *current={}; relay(nullptr,0,nullptr,nullptr); s->loop.clear();
}
void firstInvitation() {
  apiEnabled=true;
  std::promise<std::string> message;
  auto result=message.get_future();
  relay(nullptr,0,[](void* out,const char* bytes,size_t n) {
    static_cast<std::promise<std::string>*>(out)->set_value(std::string(bytes,n)); return 0;
  },&message);
  const std::string hello=R"(yg {"re":1,"ok":true,"result":{"game":{"slug":"game"},"netBroker":{"mode":"internet"},"app":true}})";
  heard(nullptr,hello.data(),hello.size());
  assert(!get()); // no worker for the ordinary launch hello
  const std::string join=R"(yg {"push":{"type":"join","room":"abcdef"}})";
  heard(nullptr,join.data(),join.size());
  assert(result.wait_for(std::chrono::seconds(3))==std::future_status::ready);
  const auto request=value(result.get().substr(3));
  assert(str(request,"type")=="mpFriendRoom" && str(request,"room")=="abcdef");
  relay(nullptr,0,nullptr,nullptr);
  close(nullptr);
}
void relayReceiptShutdown() {
  for (bool queued : {false,true}) {
    yg_config cfg{}; cfg.game_slug=""; cfg.log=[](void*,int,const char*){};
    assert(yg_init(&cfg)==0 && !yg__g.thread_up);
    auto s=fixture();
    auto& site=static_cast<Site&>(*s->platform);
    site.failUploads=true;
    assert(relay(nullptr,0,[](void*,const char*,size_t){assert(false);return 1;},nullptr)==1);
    yg__g.relay_host=&HOST;
    s->relayed=true;
    s->loop.turn();
    MATCH.receipt("last",4);
    if (queued) {
      s->loop.turn();
      assert(s->outgoing.size()==1 && !site.uploadAttempts);
    }
    // No pump in between. Stdio shutdown only calls relay(NULL), never host.close.
    std::thread worker([s]{ s->loop.run(); s->stopped.set_value(); });
    yg_shutdown();
    worker.join();
    assert(!relayUp() && !get() && site.uploadAttempts==1 && site.journal.size()==2);
    assert(site.requests.back().body=="last");
    s->loop.clear(); shuttingDown=false; // normally reset by ensure's worker
  }
}
void shutdown() {
  yougame_online_replay_root("first");
  auto s=ensure();assert(s);std::weak_ptr<Session> weak=s;
  yougame_online_replay_root("late");
  assert(s->platform->replayBase=="first");
  // Exercise the real worker. Pending timers and tasks must release their
  // Session captures even when close stops the loop during the first turn.
  s->loop.post([s]{
    s->loop.after(60000,[keep=s]{});
    s->loop.post([keep=s]{});
  });
  s.reset();
  close(nullptr);
  // The worker can drop its own reference just after signalling completion.
  for (int i=0; !weak.expired() && i<100; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  assert(weak.expired() && !shuttingDown);
}
void runtime(bool app) {
  Session s;apiEnabled=true; // this game called yougame_online_match()
  auto site=std::make_unique<Site>("alice");auto* fake=site.get();
  fake->secrets["https://staging.yougame.co/game"]=R"({"refresh":"fixture","client":"fixture","id":"u-alice","name":"alice"})";
  s.platform=std::move(site);s.config.slug="game";s.config.version="v1";s.config.staging=true;
  s.privateHost={&s,privateOpen,privateWrite,privateClose,privateHeard,privateConnects,nullptr};
  s.makeHost(s.config);
  s.match=std::make_unique<Match>(s.loop,*s.platform,s.config,[&](const std::string& line){s.outgoing.push_back(line);return true;});
  std::vector<std::string> heardByGame;
  s.gameTo=&heardByGame;
  s.gameSay=[](void* to,const char* p,size_t n){static_cast<std::vector<std::string>*>(to)->emplace_back(p,n);};

  yg_config cfg{};cfg.game_slug="";cfg.log=[](void*,int,const char*){};
  assert(yg_init(&cfg)==0 && yg_transport_kind()==YG_TRANSPORT_NONE && !yg__g.thread_up);
  // No endpoint is opened. This substitutes only the header's already-established channel.
  yg__g.transport=YG_TRANSPORT_LOCAL;yg__g.local_state=YG__CONNECTED;yg__g.hello_done=1;yg__g.ready=1;
  s.client=true;s.connected=true;privateOpen(&s,1,yg__host_say,nullptr);
  int appCalls=0,nativeCalls=0;
  Host appHost(s.loop,*s.platform,true,[&](const std::string& text){
    auto v=value(text.substr(text.find('{')));
    if(auto* r=const_cast<V*>(v.get("result"))) if(auto* b=const_cast<V*>(r->get("netBroker"))) {
      for(auto& [k,item]:r->object)if(k=="app")item.boolean=true;
      b->object.emplace_back("own",value("1"));
    }
    const auto line="yg "+dump(v)+"\n";privateHeard(&s,line.data(),line.size());
  });
  s.match->find("queue","{}");
  for(int i=0;i<100;++i) {
    s.pump();
    while(auto* out=yg__take_out()) {
      if(app && !privateConnects(&s,out->line,out->len)) {++appCalls;appHost.line(std::string(out->line,out->len));}
      else {++nativeCalls;assert(privateWrite(&s,out->line,out->len)==1);}
      free(out->line);free(out);
    }
    s.loop.turn();
  }
  char statusText[1024];assert(s.match->status(statusText,sizeof statusText)>0);
  assert(str(value(statusText),"phase")=="queue" && fake->tickets==1 && fake->wires.size()==1);
  assert(fake->wires[0]->url.find("accept=1")!=std::string::npos && heardByGame.empty());
  assert(nativeCalls>0 && (app?appCalls>0 && s.privateOwn.load():appCalls==0));
  // An ordinary game's answer remains public; a private late answer never escapes.
  s.said("yg {\"re\":27,\"ok\":true,\"result\":{}}\n");assert(heardByGame.size()==1);
  s.said("yg "+Object().num("re",PRIVATE_ID+0x100000001LL).flag("ok",true).raw("result","{}").text());assert(heardByGame.size()==1);
  s.closing=true;s.match->cancel();s.loop.turn();s.host->end();appHost.end();s.loop.turn();
  yg_shutdown();s.client=false;
  // Destroy hosts while their callback targets and the match still exist.
  s.host.reset();s.retired.clear();
}
}
void untouchedWithoutApi() { // a game that never called yougame_online_match() keeps today's behaviour
  apiEnabled=false;Session s;
  s.platform=std::make_unique<Site>("alice");s.config.slug="game";s.config.version="v1";
  s.match=std::make_unique<Match>(s.loop,*s.platform,s.config,[&](const std::string& line){s.outgoing.push_back(line);return true;});
  std::vector<std::string> heard;s.gameTo=&heard;
  s.gameSay=[](void* to,const char* p,size_t n){static_cast<std::vector<std::string>*>(to)->emplace_back(p,n);};
  s.said("yg {\"push\":{\"type\":\"join\",\"room\":\"r1\"}}\n");s.loop.turn();
  char text[1024];assert(s.match->status(text,sizeof text)>0 && str(value(text),"phase")!="room");
  assert(s.outgoing.empty() && heard.size()==1);
}
int main() {untouchedWithoutApi();runtime(false);runtime(true);routing();retiredCallbacks();snapshotsAndInvites();unknownMode();appInvite(false);appInvite(true);firstInvitation();relayReceiptShutdown();shutdown();appStaging();std::cout<<"match runtime routing, snapshots and shutdown passed (no IPC/network)\n";}
