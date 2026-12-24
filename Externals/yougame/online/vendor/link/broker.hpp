// Trusted app side only. Never compiled into yougame-links. No PID lookup: both process objects
// came from launchers before their children ran and are held for the whole transaction.
#pragma once
#include <windows.h>
#include <sddl.h>
#include <array>
#include <cstring>
#include "ring.hpp"
#include "handle-transfer.hpp"
namespace yglink {
struct BrokerChannel {
  std::array<HANDLE, 3> objects{};
  std::array<std::array<HANDLE, 3>, 2> remote{}; // game, helper; values private to each process
  uint8_t* view = nullptr;
  ~BrokerChannel() { close(); }
  void close() {
    if (view) {
      section::store_release(view + section::OFF_CLOSED, 1);
      if (objects[2]) SetEvent(objects[2]);
      UnmapViewOfFile(view);
      view = nullptr;
    }
    for (HANDLE& h : objects) if (h) { CloseHandle(h); h = nullptr; }
    // Published handles belong to their recipients. Revoking them later would risk closing a
    // reused handle. The job closes helper copies; the game closes its copies or exits.
  }
  bool create(HANDLE game, DWORD gamePid, HANDLE helper, DWORD helperPid) {
    if (view || !game || !helper || gamePid == helperPid ||
        GetProcessId(game) != gamePid || GetProcessId(helper) != helperPid ||
        WaitForSingleObject(game, 0) != WAIT_TIMEOUT || WaitForSingleObject(helper, 0) != WAIT_TIMEOUT)
      return false;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    // Unnamed, non-inheritable, owner-only DACL, low mandatory label for both AppContainers.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;GA;;;OW)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof sa, descriptor, FALSE};
    objects[0] = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, section::SIZE, nullptr);
    objects[1] = CreateEventW(&sa, FALSE, FALSE, nullptr);
    objects[2] = CreateEventW(&sa, FALSE, FALSE, nullptr);
    LocalFree(descriptor);
    view = objects[0] ? static_cast<uint8_t*>(MapViewOfFile(objects[0], FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, section::SIZE)) : nullptr;
    if (!view || !objects[1] || !objects[2]) { close(); return false; }
    std::memset(view, 0, section::SIZE);
    section::init(view);
    const HANDLE processes[2] = {game, helper};
    const DWORD rights[3] = {FILE_MAP_READ | FILE_MAP_WRITE, SYNCHRONIZE | EVENT_MODIFY_STATE,
                             SYNCHRONIZE | EVENT_MODIFY_STATE};
    const bool ok = transfer_handles(objects, remote,
      [&](int t, int o, HANDLE h, HANDLE* out) {
        return DuplicateHandle(GetCurrentProcess(), h, processes[t], out, rights[o], FALSE, 0) != 0;
      }, [&](int t, HANDLE h) {
        DuplicateHandle(processes[t], h, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      });
    if (!ok) close();
    return ok;
  }
};
}
