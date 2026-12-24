/* YouGame's online library for a game started on its own: sign-in in the player's browser and online
 * play, without the YouGame app. With the app open, it makes the game's connections and the app answers
 * the rest. Put yougame_online.dll (Mac: libyougame_online.dylib, or in the .app's Frameworks; Linux:
 * libyougame_online.so) next to the game's program and set
 *
 *   config.host = yg_online_host();   // before yg_init
 *
 * NULL (no library there) leaves everything as it was: online play then needs the app. */
#ifndef YOUGAME_ONLINE_H
#define YOUGAME_ONLINE_H
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "yougame.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <stdint.h>
#endif
#endif

/* C-only. All calls are safe from the frame/driver thread. Requests are asynchronous.
 * take_match: call link first; bytes copied once; 0 pending, -1 failed, -2 buffer too small (ticket kept).
 * status: JSON bytes excluding NUL; negative = required capacity including NUL (no partial JSON).
 * link: 1 fills an omc_link, once; 0 not ready/already handed. Driver must call done exactly once.
 * receipt: copies raw bytes before returning. match_over and cancel leave the room.
 * A link's done() after its ticket was taken counts as match_over (version 2 libraries). */

/* Version 2: next() is the only call a game makes while it waits; find and cancel start and stop.
 * Call it every frame (or from a timer) with the same event. Returns ev->kind:
 *   YG_MATCH_NOTHING  nothing new since the last call;
 *   YG_MATCH_STATUS   phase or text changed: show ev->text as is ("" = nothing to show);
 *   YG_MATCH_READY    a match: *link_out (an omc_link) and ev->ticket are handed over together, once.
 *                     Pass them to omc_drv_link and omc_drv_ticket. The driver calls link done
 *                     exactly once; that ends the match here too, so no match_over is needed;
 *   YG_MATCH_FAILED   the search ended without a match; ev->text says why.
 * ev->phase and ev->text always hold the current state. The next call wipes the previous ticket.
 * Receipts: a driver without host.receipt writes .receipt files in <data dir>/Receipts; the library uploads
 * and deletes them (data dir: "omc_data_dir" in yougame-native.json, else $OMC_DATA_DIR). */
/* find()'s modes. Anything else fails at once (FAILED, and the log names the mode), with no sign-in.
 *   QUEUE  "{}" (or {"mode":"ranked"|"unranked","ranked":true|false}): matchmaking;
 *          {"ask_sign_in":false} returns signed-out failures without opening a browser.
 *          {"guest":true} (or "guest": true in yougame-native.json): a guest search of the shared pool, no YouGame
 *          account and no sign-in: POST /api/omc/queue signed by the search's session key, then the same queue,
 *          proposal, accept and go. Needs omc_fingerprint; takes "channel" and "own_mm". A refusal is FAILED at once.
 *   FRIEND {"name":"Ada"}: both players name each other;  ROOM {"room":"abcdef"}: join that room;
 *   INVITE "{}": the app's friend picker (needs the YouGame app). */
#define YG_MATCH_MODE_QUEUE "queue"
#define YG_MATCH_MODE_FRIEND "friend"
#define YG_MATCH_MODE_ROOM "room"
#define YG_MATCH_MODE_INVITE "invite"
enum { YG_MATCH_NOTHING = 0, YG_MATCH_STATUS = 1, YG_MATCH_READY = 2, YG_MATCH_FAILED = 3 };
typedef struct yg_match_event {
  int kind;
  char phase[16];   /* idle, signing_in, queue, proposed, room, matched */
  char text[512];   /* UTF-8, NUL-terminated */
  size_t ticket_len;
  char ticket[8192]; /* YG_MATCH_READY: NAME=value lines, not NUL-terminated */
} yg_match_event;

typedef struct yg_match_api {
  void (*find)(const char *mode, const char *target_json);
  void (*cancel)(void);
  int (*take_match)(void *buf, size_t cap);
  int (*link)(void *out_link_struct_of_4_members);
  int (*status)(char *buf, size_t cap);
  void (*receipt)(const void *bytes, size_t len);
  void (*match_over)(void);
  /* Version 2; NULL from an older library. link_out: an omc_link (or any {ctx, send, read, done}). */
  int (*next)(yg_match_event *ev, void *link_out);
  /* Version 3; NULL from an older library. A game whose own matchmaker searches beside this queue (the
   * dual queue: the first proposal pauses the other queue) holds it: 1 pauses the queue ticket (it keeps its
   * place and gets no proposal), 0 resumes it. While this queue's own proposal is pending, status/next report
   * phase "proposed"; one that falls through goes back to "queue". */
  void (*hold)(int paused);
} yg_match_api;

/* All entry points resolve the identical library, from the game's folder only. Never unload:
 * a driver's link may outlive a header/host session. */
static inline void *yg_online_symbol(const char *name) {
#ifdef _WIN32
  wchar_t path[1024], *end;
  HMODULE library;
  FARPROC entry;
  DWORD n = GetModuleFileNameW(NULL, path, 1024);
  if (!n || n >= 1000) return NULL;
  end = path + n;
  while (end > path && end[-1] != L'\\' && end[-1] != L'/') end--;
  lstrcpyW(end, L"yougame_online.dll"); /* from the game's own folder only */
  library = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!library) return NULL;
  entry = GetProcAddress(library, name);
#else
  void *library = NULL, *entry;
#ifdef __APPLE__
  char path[1200], *end;
  uint32_t size = 1100;
  if (_NSGetExecutablePath(path, &size) != 0) return NULL;
  end = strrchr(path, '/');
  if (!end) return NULL;
  strcpy(end + 1, "libyougame_online.dylib"); /* from the game's own folder or .app only */
  library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!library) {
    strcpy(end + 1, "../Frameworks/libyougame_online.dylib");
    library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  }
#else
  library = dlopen("$ORIGIN/libyougame_online.so", RTLD_NOW | RTLD_LOCAL); /* the game's own folder only */
#endif
  if (!library) return NULL;
  entry = dlsym(library, name);
#endif
  { void *symbol = NULL; memcpy(&symbol, &entry, sizeof symbol); return symbol; }
}
/* Optional C export for games linking the library directly. Returns 0 or 1 without
 * starting a session. A negative request inherits the native configuration. */
#ifdef __cplusplus
extern "C"
#endif
#if defined(_WIN32) && defined(YOUGAME_ONLINE_IMPLEMENTATION)
__declspec(dllexport)
#endif
int yougame_online_staging(int requested);

/* Before yg_init: cfg.staging = yg_online_staging_resolve(-1);
 * With an older or absent library only the app and explicit request are available. */
static inline int yg_online_staging_resolve(int requested) {
  typedef int (*resolve_fn)(int);
  resolve_fn resolve;
  void *entry = yg_online_symbol("yougame_online_staging");
  if (entry) {
    memcpy(&resolve, &entry, sizeof resolve);
    return resolve(requested);
  }
  {
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
    const char *app = getenv("YOUGAME_STAGING");
    return (app && !strcmp(app, "1")) || requested > 0;
  }
}
/* Optional absolute UTF-8 replay data root, before yg_init. A replays_dir in the
 * native config still wins. Older libraries use their normal default. */
static inline void yg_online_replay_root(const char *path) {
  typedef void (*set_root)(const char *);
  set_root call;
  void *entry = yg_online_symbol("yougame_online_replay_root");
  if (!entry) return;
  memcpy(&call, &entry, sizeof call);
  call(path);
}
static inline const yg_host *yg_online_host(void) {
  typedef const yg_host *(*yg_online_entry)(int version);
  yg_online_entry call;
  void *entry = yg_online_symbol("yougame_online_host");
  static yg_host older;
  const yg_host *host;
  if (!entry) return NULL;
  memcpy(&call, &entry, sizeof call);
  host = call(3);
  if (host) return host;
  memset(&older, 0, sizeof older);
  host = call(2); /* an older library: its yg_host ends at connects (no stdio relay) */
  if (host) {
    memcpy(&older, host, offsetof(yg_host, relay));
    return &older;
  }
  host = call(1); /* older still: its yg_host ends at close */
  if (!host) return NULL;
  memcpy(&older, host, offsetof(yg_host, heard));
  return &older;
}
static inline const yg_match_api *yg_online_match(void) {
  typedef const yg_match_api *(*yg_match_entry)(int version);
  yg_match_entry call;
  void *entry = yg_online_symbol("yougame_online_match");
  if (!entry) return NULL;
  static yg_match_api older;
  const yg_match_api *api;
  memcpy(&call, &entry, sizeof call);
  api = call(3);
  if (api) return api;
  memset(&older, 0, sizeof older);
  api = call(2); /* an older library: its table ends at next */
  if (api) {
    memcpy(&older, api, offsetof(yg_match_api, hold));
    return &older;
  }
  api = call(1); /* older still: its table ends at match_over */
  if (!api) return NULL;
  memcpy(&older, api, offsetof(yg_match_api, next));
  return &older;
}
#endif
