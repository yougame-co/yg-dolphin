#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "yougame_online.h"
#include <assert.h>
#include <stdio.h>
static void staging_env(const char *value) {
#ifdef _WIN32
  assert(_putenv_s("YOUGAME_STAGING",value)==0);
#else
  assert((*value?setenv("YOUGAME_STAGING",value,1):unsetenv("YOUGAME_STAGING"))==0);
#endif
}
int main(int argc,char** argv) {
  const yg_match_api* m=yg_online_match();
  assert((yg_online_symbol("yougame_online_staging")!=NULL)==(argc==1));
  staging_env("1");
  assert(yg_online_staging_resolve(0)==1 && yg_online_staging_resolve(-1)==1);
  staging_env("01");
  assert(yg_online_staging_resolve(0)==0 && yg_online_staging_resolve(1)==1);
  staging_env("");
  if (argc>1) assert(yg_online_staging_resolve(-1)==0); /* no library or missing export */
  yg_online_replay_root(NULL); /* safe with an old or absent library */
  if (argc>1 && argv[1][0]=='v') {
    assert(m && m->cancel && !m->hold);
    if (argv[1][1]=='1') assert(!m->next);
    else assert(m->next && m->next(NULL,NULL)==17);
    return 0;
  }
  if (argc>1) {assert(!m);puts("match loader without library: ok");return 0;}
  assert(m && yg_online_host() && yg_online_symbol("yougame_online_replay_root"));
  {
    typedef const yg_match_api* (*entry_fn)(int);
    entry_fn entry;
    void* symbol=yg_online_symbol("yougame_online_match");
    memcpy(&entry,&symbol,sizeof entry);
    assert(entry(3)==m && entry(2)==m && entry(1)==m && !entry(0) && !entry(4));
  }
  assert(m->find && m->cancel && m->take_match && m->link && m->status && m->receipt && m->match_over && m->next && m->hold);
  {
    char text[1024];
    assert(m->status(text,sizeof text)>0 && strstr(text,"\"phase\":\"idle\""));
    assert(m->status(text,1)<0 && !m->take_match(text,sizeof text) && !m->link(text));
    m->hold(1);m->hold(0);m->cancel();m->match_over();m->receipt(NULL,0);
  }
  {
    static yg_match_event ev;
    char link[64];
    ev.ticket_len=5;memset(ev.ticket,'x',sizeof ev.ticket);
    assert(m->next(&ev,link)==YG_MATCH_NOTHING || ev.kind==YG_MATCH_STATUS);
    assert(ev.ticket_len==0 && ev.ticket[0]==0 && ev.ticket[sizeof ev.ticket-1]==0 && !strcmp(ev.phase,"idle"));
    assert(m->next(NULL,link)==YG_MATCH_NOTHING);
  }
  assert(!strcmp(YG_MATCH_MODE_QUEUE,"queue") && !strcmp(YG_MATCH_MODE_FRIEND,"friend") && !strcmp(YG_MATCH_MODE_ROOM,"room") && !strcmp(YG_MATCH_MODE_INVITE,"invite"));
  puts("match C ABI and local loader: ok");return 0;
}
