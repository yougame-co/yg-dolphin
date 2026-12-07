#include "win.hpp"

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <wincred.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <climits>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

#include "embed.hpp"
#include "ring.hpp"

namespace {
using namespace ygonline;
constexpr size_t LIMIT = 1024 * 1024;
using Clock = std::chrono::steady_clock;

template<class F> void quiet(F&& f) noexcept {
  try { f(); } catch (...) {}
}

std::wstring wide(const std::string& text) {
  if (text.empty() || text.size() > INT_MAX) return {};
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0);
  if (!n) return {};
  std::wstring out(size_t(n), L'\0');
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), out.data(), n))
    return {};
  return out;
}

std::string narrow(const std::wstring& text) {
  if (text.empty() || text.size() > INT_MAX) return {};
  const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
  if (!n) return {};
  std::string out(size_t(n), '\0');
  if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()), out.data(), n, nullptr, nullptr))
    return {};
  return out;
}

std::wstring variable(const wchar_t* name) {
  const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
  if (!n || n > 32768) return {};
  std::wstring out(size_t(n), L'\0');
  const DWORD got = GetEnvironmentVariableW(name, out.data(), n);
  if (!got || got >= n) return {};
  out.resize(got);
  return out;
}

// Up to `most` bytes of one file, or nothing.
std::string readSmall(const std::wstring& path, size_t most) {
  if (path.empty()) return {};
  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return {};
  std::string out;
  LARGE_INTEGER size{};
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && uint64_t(size.QuadPart) <= most) {
    out.resize(size_t(size.QuadPart));
    DWORD got = 0;
    size_t done = 0;
    while (done < out.size() && ReadFile(file, out.data() + done, DWORD(out.size() - done), &got, nullptr) && got)
      done += got;
    out.resize(done);
  }
  CloseHandle(file);
  return out;
}

// Queue folders and their files: lower-case letters, digits and '-', so no name reaches outside its folder.
bool plainName(const std::string& name) {
  if (name.empty() || name.size() > 64) return false;
  for (const char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
  return true;
}
// %LOCALAPPDATA%\yougame-online\<name>, the player's own. Empty: there is nowhere to keep one.
std::wstring queueFolder(const std::string& name) {
  const std::wstring base = variable(L"LOCALAPPDATA");
  if (base.size() < 3 || base[1] != L':' || !plainName(name)) return {};
  std::wstring path = base + L"\\yougame-online";
  CreateDirectoryW(path.c_str(), nullptr);
  path += L"\\" + wide(name);
  CreateDirectoryW(path.c_str(), nullptr);
  const DWORD kind = GetFileAttributesW(path.c_str());
  if (kind == INVALID_FILE_ATTRIBUTES || !(kind & FILE_ATTRIBUTE_DIRECTORY) || (kind & FILE_ATTRIBUTE_REPARSE_POINT))
    return {};
  return path;
}
constexpr size_t QUEUED_MOST = 256 * 1024;

struct Url {
  std::wstring host, path;
  INTERNET_PORT port = 0;
  bool secure = true;
  // plain: http:// is allowed too (a matchmaker's results log on a private network).
  bool parse(const std::string& text, bool websocket = false, bool plain = false) {
    secure = !(plain && !websocket && text.compare(0, 7, "http://") == 0);
    const std::string prefix = websocket ? "wss://" : secure ? "https://" : "http://";
    if (text.compare(0, prefix.size(), prefix) != 0 || text.find_first_of("\r\n") != std::string::npos ||
        text.find('\0') != std::string::npos) return false;
    std::wstring input = wide(websocket ? "https://" + text.substr(prefix.size()) : text);
    if (input.empty()) return false;
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof parts;
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(input.c_str(), DWORD(input.size()), 0, &parts) ||
        parts.nScheme != (secure ? INTERNET_SCHEME_HTTPS : INTERNET_SCHEME_HTTP) || !parts.dwHostNameLength ||
        parts.dwUserNameLength || parts.dwPasswordLength) return false;
    host.assign(parts.lpszHostName, parts.dwHostNameLength);
    path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (path.empty()) path = L"/";
    if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    if (path.find(L'#') != std::wstring::npos) return false;
    port = parts.nPort;
    return true;
  }
};

struct Internet {
  HINTERNET value = nullptr;
  explicit Internet(HINTERNET h = nullptr) : value(h) {}
  ~Internet() { if (value) WinHttpCloseHandle(value); }
  Internet(const Internet&) = delete;
  Internet& operator=(const Internet&) = delete;
};

// Closing the request interrupts synchronous WinHTTP even if a peer keeps trickling bytes.
class Deadline {
public:
  explicit Deadline(HINTERNET handle) : handle_(handle), timer_([this] {
    std::unique_lock lock(m_);
    if (!cv_.wait_for(lock, std::chrono::seconds(30), [this] { return done_; })) {
      expired_ = true;
      if (handle_) WinHttpCloseHandle(handle_);
      handle_ = nullptr;
    }
  }) {}
  ~Deadline() {
    {
      std::lock_guard lock(m_);
      done_ = true;
      cv_.notify_one();
    }
    timer_.join();
    if (handle_) WinHttpCloseHandle(handle_);
  }
  void cancel() {
    std::lock_guard lock(m_);
    expired_ = true;
    if (handle_) WinHttpCloseHandle(handle_);
    handle_ = nullptr;
  }
  bool expired() {
    std::lock_guard lock(m_);
    return expired_;
  }
private:
  std::mutex m_;
  std::condition_variable cv_;
  bool done_ = false, expired_ = false;
  HINTERNET handle_;
  std::thread timer_;
};

struct Request {
  Internet session, connection;
  HINTERNET handle = nullptr;  // Deadline owns this handle as soon as prepare succeeds.
  bool prepare(const Url& url, const wchar_t* method, bool persistent = false) {
    // Agents' test runs carry the app's own test mark, so the site queues them apart from players.
    const bool agent = GetEnvironmentVariableW(L"YOUGAME_TEST_LABEL", nullptr, 0) > 0;
    session.value = WinHttpOpen(agent ? L"YouGameOnline/1 YouGameAgentTest/1" : L"YouGameOnline/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session.value ||
        !WinHttpSetTimeouts(session.value, 10000, 10000, 30000, persistent ? 0 : 30000)) return false;
    connection.value = WinHttpConnect(session.value, url.host.c_str(), url.port, 0);
    if (!connection.value) return false;
    handle = WinHttpOpenRequest(connection.value, method, url.path.c_str(), nullptr,
                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, url.secure ? WINHTTP_FLAG_SECURE : 0);
    if (!handle) return false;
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(handle, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy)) {
      WinHttpCloseHandle(handle);
      handle = nullptr;
      return false;
    }
    // Never forward a Windows login to an endpoint or a proxy without the player's say-so.
    DWORD auth = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    WinHttpSetOption(handle, WINHTTP_OPTION_AUTOLOGON_POLICY, &auth, sizeof auth);
    return true;
  }
};

HttpReply fetch(const HttpRequest& input) {
  HttpReply out;
  Url url;
  // Plain http only where the caller allows it, and never with the player's token.
  if (!url.parse(input.url, false, input.plain && input.bearer.empty()) || input.body.size() > MAXDWORD || input.method.empty() ||
      input.method.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") != std::string::npos ||
      input.type.find_first_of("\r\n") != std::string::npos ||
      input.bearer.find_first_of("\r\n") != std::string::npos ||
      input.bearer.find('\0') != std::string::npos || input.type.find('\0') != std::string::npos) return out;
  Request request;
  const auto method = wide(input.method);
  if (!request.prepare(url, method.c_str())) return out;
  Deadline deadline(request.handle);
  std::wstring headers;
  if (!input.type.empty()) headers += L"Content-Type: " + wide(input.type) + L"\r\n";
  if (!input.bearer.empty()) headers += L"Authorization: Bearer " + wide(input.bearer) + L"\r\n";
  const bool sent = WinHttpSendRequest(request.handle, headers.c_str(), DWORD(headers.size()),
      input.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(input.body.data()),
      DWORD(input.body.size()), DWORD(input.body.size()), 0) != 0;
  if (!headers.empty()) SecureZeroMemory(headers.data(), headers.size() * sizeof(wchar_t));
  if (!sent || !WinHttpReceiveResponse(request.handle, nullptr)) return {};
  DWORD status = 0, size = sizeof status;
  if (!WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX)) return {};
  out.status = int(status);
  wchar_t retry[32]{};
  size = sizeof retry;
  if (WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_CUSTOM, L"Retry-After", retry, &size,
                          WINHTTP_NO_HEADER_INDEX)) {
    int seconds = 0;
    bool valid = retry[0] != 0;
    for (const wchar_t* p = retry; *p; ++p) {
      if (*p < L'0' || *p > L'9' || seconds > (INT_MAX - int(*p - L'0')) / 10) { valid = false; break; }
      seconds = seconds * 10 + int(*p - L'0');
    }
    if (valid) out.retryAfter = seconds;
  }
  char buffer[16384];
  for (;;) {
    DWORD got = 0;
    if (!WinHttpReadData(request.handle, buffer, sizeof buffer, &got)) return {};
    if (!got) break;
    if (got > LIMIT - out.body.size()) return {};
    out.body.append(buffer, got);
  }
  return deadline.expired() ? HttpReply{} : out;
}

struct Dispatch : std::enable_shared_from_this<Dispatch> {
  explicit Dispatch(Loop& loop) : loop(loop) {}
  Loop& loop;
  std::recursive_mutex gate;
  std::mutex posting;
  bool alive = true;
  void post(std::function<void()> callback) noexcept {
    quiet([&] {
      std::lock_guard lock(posting);
      if (!alive) return;
      auto self = shared_from_this();
      loop.post([self, callback = std::move(callback)] {
        quiet([&] {
          std::lock_guard lock(self->gate);
          {
            std::lock_guard postingLock(self->posting);
            if (!self->alive) return;
          }
          if (callback) callback();
        });
      });
    });
  }
  void stop() {
    std::lock_guard lock(gate);
    std::lock_guard postingLock(posting);
    alive = false;
  }
};

struct SocketState : std::enable_shared_from_this<SocketState> {
  std::shared_ptr<Dispatch> dispatch;
  std::recursive_mutex callbackMutex;
  WsHandlers callbacks;
  bool alive = true;
  std::mutex mutex;
  std::condition_variable changed;
  HINTERNET socket = nullptr;
  std::shared_ptr<Deadline> handshake;
  bool opened = false, closing = false, finished = false, peerClosed = false;
  int closeCode = 1000, peerCode = 1006;
  std::string peerReason;
  std::string closeReason;
  Clock::time_point closeAt{};
  std::deque<std::string> queue;
  size_t waiting = 0, maximum;

  SocketState(std::shared_ptr<Dispatch> d, size_t limit, WsHandlers on)
      : dispatch(std::move(d)), callbacks(std::move(on)), maximum(limit) {}

  void deliver(std::function<void(WsHandlers&)> action) {
    auto self = shared_from_this();
    dispatch->post([self, action = std::move(action)] {
      std::lock_guard lock(self->callbackMutex);
      // Copy the function before calling: a callback may destroy its own Ws.
      if (self->alive) action(self->callbacks);
    });
  }
  void finish(int code = 1006, std::string reason = {}, bool failed = true) {
    {
      std::lock_guard lock(mutex);
      if (finished) return;
      finished = true;
      opened = false;
      changed.notify_all();
      deliver([code, reason = std::move(reason), failed](WsHandlers& on) {
        auto callback = on.close;
        if (callback) callback(code, reason, failed);
      });
    }
  }
  void shutdown(int code, const std::string& reason) {
    std::lock_guard lock(mutex);
    if (closing || finished) return;
    closing = true;
    closeCode = code;
    closeReason = reason;
    closeAt = Clock::now() + std::chrono::seconds(3);
    changed.notify_all();
  }
  void abort() {
    std::lock_guard lock(mutex);
    if (socket) WinHttpCloseHandle(socket);
    socket = nullptr;
    if (handshake) handshake->cancel();
    opened = false;
    changed.notify_all();
  }
  void watch() noexcept {
    quiet([&] {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return closing || finished; });
      if (finished) return;
      if (changed.wait_until(lock, closeAt, [&] { return finished; })) return;
      lock.unlock();
      abort();
      finish();
    });
  }
  void write() noexcept {
    try {
      for (;;) {
        std::string text, reason;
        int code = 1000;
        HINTERNET handle = nullptr;
        bool closeFrame = false, peer = false;
        {
          std::unique_lock lock(mutex);
          changed.wait(lock, [&] { return finished || ((!queue.empty() || closing) && socket); });
          if (finished) return;
          handle = socket;
          if (!queue.empty()) {
            text = std::move(queue.front());
            queue.pop_front();
          } else {
            closeFrame = true;
            code = closeCode;
            reason = closeReason;
            peer = peerClosed;
          }
        }
        if (closeFrame) {
          // Only this writer sends a close, after every accepted text message.
          if (!peer && WinHttpWebSocketShutdown(handle, USHORT(code), reason.data(), DWORD(reason.size()))) {
            finish(); return;
          }
          {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return finished || peerClosed; });
            if (finished) return;
            code = peerCode;
            reason = peerReason;
          }
          const USHORT replyCode = code == 1005 ? 1000 : USHORT(code);
          if (WinHttpWebSocketClose(handle, replyCode, reason.data(), DWORD(reason.size()))) finish();
          else finish(code, reason, false);
          return;
        }
        const DWORD error = WinHttpWebSocketSend(handle, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                                 text.data(), DWORD(text.size()));
        {
          std::lock_guard lock(mutex);
          waiting -= text.size();
        }
        if (error) { finish(); return; }
      }
    } catch (...) { quiet([&] { finish(); }); }
  }
  void read(const std::string& address) noexcept {
    std::thread writer, timer;
    Request request;
    try {
      timer = std::thread([self = shared_from_this()] { self->watch(); });
      auto receive = [&] {
        Url url;
        if (!url.parse(address, true) || !request.prepare(url, L"GET", true)) return;
        {
          auto deadline = std::make_shared<Deadline>(request.handle);
          {
            std::lock_guard lock(mutex);
            handshake = deadline;
            if (finished) return;
          }
          if (!WinHttpSetOption(request.handle, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
              !WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA,
                                  0, 0, 0) || !WinHttpReceiveResponse(request.handle, nullptr)) return;
          HINTERNET upgraded = WinHttpWebSocketCompleteUpgrade(request.handle, 0);
          if (!upgraded) return;
          std::lock_guard lock(mutex);
          if (finished || deadline->expired()) { WinHttpCloseHandle(upgraded); return; }
          socket = upgraded;
          handshake.reset();
          opened = !closing;
          deliver([](WsHandlers& on) { auto callback = on.open; if (callback) callback(); });
        }
        DWORD timeout = 3000, infinite = 0;
        HINTERNET handle;
        { std::lock_guard lock(mutex); handle = socket; }
        if (!handle) return;
        WinHttpSetOption(handle, WINHTTP_OPTION_WEB_SOCKET_CLOSE_TIMEOUT, &timeout, sizeof timeout);
        WinHttpSetOption(handle, WINHTTP_OPTION_RECEIVE_TIMEOUT, &infinite, sizeof infinite);
        writer = std::thread([self = shared_from_this()] { self->write(); });
        char buffer[16384];
        std::string message;
        for (;;) {
          { std::lock_guard lock(mutex); handle = socket; }
          if (!handle) return;
          DWORD got = 0;
          WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
          if (WinHttpWebSocketReceive(handle, buffer, sizeof buffer, &got, &type)) return;
          if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            USHORT code = 1006;
            char reason[123];
            DWORD length = 0;
            if (WinHttpWebSocketQueryCloseStatus(handle, &code, reason, sizeof reason, &length)) return;
            std::unique_lock lock(mutex);
            peerClosed = true;
            peerCode = code;
            peerReason.assign(reason, length);
            if (!closing) {
              closing = true;
              closeAt = Clock::now() + std::chrono::seconds(3);
              closeCode = code == 1005 ? 1000 : code;
              closeReason = peerReason;
              // The peer has ended its data stream; it cannot accept any new application messages.
              queue.clear();
            }
            changed.notify_all();
            changed.wait(lock, [&] { return finished; });
            return;
          }
          if (type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE ||
              type == WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE) {
            shutdown(1003, "");
            continue;
          }
          if (got > maximum - message.size()) {
            message.clear();
            shutdown(1009, "");
            continue;
          }
          std::lock_guard lock(mutex);
          if (closing || finished) continue;
          message.append(buffer, got);
          if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
            deliver([text = std::move(message)](WsHandlers& on) {
              auto callback = on.message;
              if (callback) callback(text);
            });
            message.clear();
          }
        }
      };
      receive();
      {
        std::lock_guard lock(mutex);
        handshake.reset();
      }
      finish();
    } catch (...) { quiet([&] { finish(); }); }
    abort();
    if (writer.joinable()) writer.join();
    if (timer.joinable()) timer.join();
  }
};

class WinSocket final : public Ws {
public:
  explicit WinSocket(std::shared_ptr<SocketState> state) : state_(std::move(state)) {}
  ~WinSocket() override {
    {
      std::lock_guard lock(state_->callbackMutex);
      state_->alive = false;
      state_->callbacks = {};
    }
    quiet([&] { state_->shutdown(1000, ""); });
  }
  bool send(const std::string& text) override {
    std::lock_guard lock(state_->mutex);
    if (!state_->opened || state_->closing || state_->finished || text.size() > state_->maximum ||
        text.size() > LIMIT - state_->waiting ||
        state_->queue.size() >= 16384)
      return false;
    state_->queue.push_back(text);
    state_->waiting += text.size();
    state_->changed.notify_all();
    return true;
  }
  void close(int code, const std::string& reason) override {
    if (code < 1000 || code >= 5000 || code == 1004 || code == 1005 || code == 1006 || code == 1015 ||
        reason.size() > 123) state_->shutdown(1002, "");
    else state_->shutdown(code, reason);
  }
private:
  std::shared_ptr<SocketState> state_;
};

class WinPlatform final : public Platform {
public:
  WinPlatform(Loop& loop, std::function<void(const std::string&)> log)
      : dispatch_(std::make_shared<Dispatch>(loop)), log_(std::move(log)) {}
  ~WinPlatform() override {
    dispatch_->stop();
    if (linkDispatch_) linkDispatch_->stop();
    if (engine_) yglink::embed::stop(*engine_);
    closePending();
    // A game may end right after this: what is on its way (leaving a room) gets a moment to go out.
    const auto until = Clock::now() + std::chrono::milliseconds(500);
    for (const auto& one : sockets_)
      if (const auto state = one.lock()) {
        std::unique_lock lock(state->mutex);
        state->changed.wait_until(lock, until, [&] { return state->finished || !state->socket; });
      }
  }
  void http(HttpRequest request, std::function<void(HttpReply)> done) override {
    auto dispatch = dispatch_;
    std::thread([dispatch, request = std::move(request), done = std::move(done)]() mutable {
      HttpReply reply;
      quiet([&] { reply = fetch(request); });
      if (!request.bearer.empty()) SecureZeroMemory(request.bearer.data(), request.bearer.size());
      dispatch->post([done = std::move(done), reply = std::move(reply)]() mutable {
        if (done) done(std::move(reply));
      });
    }).detach();
  }
  std::unique_ptr<Ws> connect(const std::string& url, size_t maximum, WsHandlers on) override {
    auto state = std::make_shared<SocketState>(dispatch_, maximum, std::move(on));
    auto socket = std::make_unique<WinSocket>(state);
    sockets_.erase(std::remove_if(sockets_.begin(), sockets_.end(), [](const auto& one) { return one.expired(); }), sockets_.end());
    sockets_.push_back(state);
    std::thread([state, url] { state->read(url); }).detach();
    return socket;
  }
  bool openBrowser(const std::string& url) override {
    Url parsed;
    if (!parsed.parse(url)) return false;
    auto address = wide(url);
    std::thread([address = std::move(address)] {
      const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
      if (SUCCEEDED(com)) {
        ShellExecuteW(nullptr, L"open", address.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        CoUninitialize();
      }
    }).detach();
    return true;
  }
  std::string random(size_t bytes) override {
    if (bytes > ULONG_MAX) return {};
    std::string result(bytes, '\0');
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(result.data()), ULONG(bytes),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
      if (!result.empty()) SecureZeroMemory(result.data(), result.size());
      return {};
    }
    return result;
  }
  std::string loadSecret(const std::string& name) override {
    auto target = secretTarget(name);
    if (target.empty()) return {};
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(target.c_str(), CRED_TYPE_GENERIC, 0, &credential)) return {};
    std::string value;
    quiet([&] {
      if (credential->CredentialBlobSize <= 2500 && credential->CredentialBlobSize)
        value.assign(reinterpret_cast<char*>(credential->CredentialBlob), credential->CredentialBlobSize);
    });
    if (credential->CredentialBlob)
      SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    CredFree(credential);
    return value;
  }
  void saveSecret(const std::string& name, const std::string& value) override {
    auto target = secretTarget(name);
    if (target.empty() || value.size() > 2500) return;
    if (value.empty()) { CredDeleteW(target.c_str(), CRED_TYPE_GENERIC, 0); return; }
    std::string copy(value);
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.CredentialBlobSize = DWORD(copy.size());
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(copy.data());
    CredWriteW(&credential, 0);
    SecureZeroMemory(copy.data(), copy.size());
  }
  std::shared_ptr<void> lock(const std::string& name) override {
    // The same thread takes and lets go of it, as Windows asks: every caller is on the loop's.
    HANDLE mutex = CreateMutexW(nullptr, FALSE, (L"Local\\YouGame:" + wide(name)).substr(0, MAX_PATH - 1).c_str());
    if (!mutex) return std::make_shared<int>(0);  // no such lock here: one copy alone works as ever
    const DWORD got = WaitForSingleObject(mutex, 0);
    if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) { CloseHandle(mutex); return nullptr; }
    return std::shared_ptr<void>(mutex, [](HANDLE held) { ReleaseMutex(held); CloseHandle(held); });
  }
  std::string programSha256() override {
    std::wstring path(512, L'\0');
    for (;;) {
      const DWORD count = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
      if (!count) return {};
      if (count < path.size()) { path.resize(count); break; }
      if (path.size() >= 32768) return {};
      path.resize(std::min<size_t>(path.size() * 2, 32768));
    }
    if (path.compare(0, 4, L"\\\\?\\") != 0) {
      path = path.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + path.substr(2) : L"\\\\?\\" + path;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string result;
    quiet([&] {
      if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0 ||
          BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) < 0) return;
      std::vector<UCHAR> buffer(LIMIT);
      DWORD count = 0;
      for (;;) {
        if (!ReadFile(file, buffer.data(), DWORD(buffer.size()), &count, nullptr)) return;
        if (!count) break;
        if (BCryptHashData(hash, buffer.data(), count, 0) < 0) return;
      }
      UCHAR digest[32]{};
      if (BCryptFinishHash(hash, digest, sizeof digest, 0) < 0) return;
      static const char hex[] = "0123456789abcdef";
      result.resize(64);
      for (size_t i = 0; i < sizeof digest; ++i) {
        result[2 * i] = hex[digest[i] >> 4];
        result[2 * i + 1] = hex[digest[i] & 15];
      }
      SecureZeroMemory(digest, sizeof digest);
    });
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    return result;
  }
  bool startLinks(Handles* game, Handles* engine, std::function<void(std::string)> line) override {
    if (linkDispatch_) linkDispatch_->stop();
    if (engine_) yglink::embed::stop(*engine_);
    engine_.reset();
    closePending();
    if (!game || !engine) return false;
    *game = {}; *engine = {};
    std::array<HANDLE, 3> objects{};
    objects[0] = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   0, yglink::section::SIZE, nullptr);
    objects[1] = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    objects[2] = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto cleanup = [&] { for (HANDLE h : objects) if (h) CloseHandle(h); };
    if (!objects[0] || !objects[1] || !objects[2]) { cleanup(); return false; }
    auto* view = static_cast<uint8_t*>(MapViewOfFile(
        objects[0], FILE_MAP_WRITE, 0, 0, yglink::section::SIZE));
    if (!view) { cleanup(); return false; }
    std::memset(view, 0, yglink::section::SIZE);
    yglink::section::init(view);
    UnmapViewOfFile(view);
    for (size_t i = 0; i < objects.size(); ++i) {
      if (!DuplicateHandle(GetCurrentProcess(), objects[i], GetCurrentProcess(), &pending_[i],
                            0, FALSE, DUPLICATE_SAME_ACCESS)) {
        closePending(); cleanup(); return false;
      }
    }
    try {
      linkDispatch_ = std::make_shared<Dispatch>(dispatch_->loop);
      auto linksDispatch = linkDispatch_;
      engine_ = yglink::embed::start([linksDispatch, line = std::move(line)](std::string text) {
        linksDispatch->post([line, text = std::move(text)] { if (line) line(text); });
      }, values(pending_).section, values(pending_).toApp, values(pending_).toGame);
    } catch (...) {}
    if (!engine_) { closePending(); cleanup(); return false; }
    *game = values(objects);
    *engine = values(pending_);
    pending_ = {};
    return true;
  }
  void links(const std::string& command) override {
    if (!engine_) return;
    yglink::embed::command(*engine_, command);
  }
  void log(const std::string& text) override {
    quiet([&] {
      dispatch_->post([callback = log_, text] { if (callback) callback(text); });
    });
  }
  std::vector<std::string> queued(const std::string& name) override {
    std::vector<std::string> out;
    const std::wstring path = queueFolder(name);
    if (path.empty()) return out;
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((path + L"\\*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return out;
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto ticks = [](const FILETIME& t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    const uint64_t stale = ticks(now) - 36000000000ULL;  // an hour, in 100 ns
    do {
      if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      const std::string file = narrow(found.cFileName);
      if (plainName(file)) {
        out.push_back(file);
      } else if (file.find(".new-") != std::string::npos && ticks(found.ftLastWriteTime) < stale) {
        DeleteFileW((path + L"\\" + found.cFileName).c_str());  // a save that never finished
      }
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return out;
  }
  std::string loadQueued(const std::string& name, const std::string& file) override {
    const std::wstring path = queueFolder(name);
    return path.empty() || !plainName(file) ? "" : readSmall(path + L"\\" + wide(file), QUEUED_MOST);
  }
  bool saveQueued(const std::string& name, const std::string& file, const std::string& bytes) override {
    const std::wstring path = queueFolder(name);
    if (path.empty() || !plainName(file) || bytes.empty() || bytes.size() > QUEUED_MOST) return false;
    std::string mark;
    for (const unsigned char c : random(4)) {
      mark += "0123456789abcdef"[c >> 4];
      mark += "0123456789abcdef"[c & 15];
    }
    const std::wstring to = path + L"\\" + wide(file), fresh = to + L".new-" + wide(mark);
    HANDLE out = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    size_t done = 0;
    while (done < bytes.size() && WriteFile(out, bytes.data() + done, DWORD(bytes.size() - done), &wrote, nullptr) && wrote)
      done += wrote;
    const bool whole = done == bytes.size() && FlushFileBuffers(out);
    CloseHandle(out);
    if (whole && MoveFileExW(fresh.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(fresh.c_str());
    return false;
  }
  void dropQueued(const std::string& name, const std::string& file) override {
    const std::wstring path = queueFolder(name);
    if (!path.empty() && plainName(file)) DeleteFileW((path + L"\\" + wide(file)).c_str());
  }
  std::string env(const std::string& name) override {
    const std::wstring key = wide(name);
    return key.empty() ? "" : narrow(variable(key.c_str()));
  }
  std::string readFile(const std::string& path, size_t most) override { return readSmall(wide(path), most); }
private:
  std::shared_ptr<Dispatch> dispatch_, linkDispatch_;
  std::function<void(const std::string&)> log_;
  std::shared_ptr<yglink::embed::Engine> engine_;
  std::array<HANDLE, 3> pending_{};
  std::vector<std::weak_ptr<SocketState>> sockets_;
  static std::wstring secretTarget(const std::string& name) {
    if (name.empty() || name.find('\0') != std::string::npos) return {};
    auto text = wide(name);
    if (text.empty() || text.size() > CRED_MAX_GENERIC_TARGET_NAME_LENGTH - 8) return {};
    return L"YouGame:" + text;
  }
  static Handles values(const std::array<HANDLE, 3>& handles) {
    return {uint64_t(reinterpret_cast<uintptr_t>(handles[0])),
            uint64_t(reinterpret_cast<uintptr_t>(handles[1])),
            uint64_t(reinterpret_cast<uintptr_t>(handles[2]))};
  }
  void closePending() {
    for (HANDLE& h : pending_) if (h) { CloseHandle(h); h = nullptr; }
  }
};
}  // namespace

std::unique_ptr<ygonline::Platform> makePlatform(
    ygonline::Loop& loop, std::function<void(const std::string&)> log) {
  return std::make_unique<WinPlatform>(loop, std::move(log));
}
#endif
