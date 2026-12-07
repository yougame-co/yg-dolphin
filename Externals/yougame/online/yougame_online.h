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

static inline const yg_host *yg_online_host(void) {
  typedef const yg_host *(*yg_online_entry)(int version);
  yg_online_entry call;
  static yg_host older;
  const yg_host *host;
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
  entry = GetProcAddress(library, "yougame_online_host");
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
  entry = dlsym(library, "yougame_online_host");
#endif
  if (!entry) return NULL;
  memcpy(&call, &entry, sizeof call);
  host = call(2);
  if (host) return host;
  host = call(1); /* an older library: its yg_host ends at close */
  if (!host) return NULL;
  memset(&older, 0, sizeof older);
  memcpy(&older, host, offsetof(yg_host, heard));
  return &older;
}
#endif
