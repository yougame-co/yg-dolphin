// Private agent-seat faults. Only the session adapter reads the environment.
#pragma once
#include "agent_test.hpp"
#include "loop.hpp"

namespace ygonline {
namespace testfault {
enum class Pool { Block, Slow, Unavailable, Reset };

// Timers and socket callbacks may outlive the handle. A reset hides the real
// open from the caller and reports exactly one failed close.
class FaultSocket final : public Ws {
public:
  struct State {
    std::unique_ptr<Ws> socket;
    WsHandlers handlers;
    uint64_t timer = 0;
    bool reset = false;
    bool closed = false;

    void finish(int code, std::string reason, bool failed, bool disconnect = false) {
      if (closed) return;
      closed = true;
      if (disconnect && socket) socket->close(1000, "test fault");
      if (handlers.close) handlers.close(code, std::move(reason), failed);
    }
  };
  explicit FaultSocket(Loop& loop) : loop_(loop) {}
  ~FaultSocket() override {
    if (state->timer) loop_.cancel(state->timer);
  }
  bool send(const std::string& text) override {
    return !state->reset && state->socket && state->socket->send(text);
  }
  void close(int code, const std::string& reason) override {
    if (state->closed) return;
    if (state->socket) return state->socket->close(code, reason);
    if (!state->timer) return; // a refusal is already posted
    loop_.cancel(state->timer);
    state->timer = 0;
    loop_.post([s = state, code, reason] { s->finish(code, reason, false); });
  }
  std::shared_ptr<State> state = std::make_shared<State>();
private:
  Loop& loop_;
};

class PoolPlatform final : public AgentPlatform {
public:
  PoolPlatform(std::unique_ptr<Platform> inner, Loop& loop, Pool fault, int delay)
      : AgentPlatform(std::move(inner)), loop_(loop), fault_(fault), delay_(delay) {}

  void http(HttpRequest request, std::function<void(HttpReply)> done) override {
    if (!youGameHost(onlineHost(request.url))) return p_->http(std::move(request), std::move(done));
    if (fault_ == Pool::Slow) {
      std::weak_ptr<Platform> weak = p_;
      loop_.after(delay_, [weak, request = std::move(request), done = std::move(done)]() mutable {
        if (auto p = weak.lock()) p->http(std::move(request), std::move(done));
      });
    } else if (fault_ == Pool::Reset) {
      p_->http(std::move(request), [done = std::move(done)](HttpReply) { if (done) done({}); });
    } else {
      loop_.post([done = std::move(done), unavailable = fault_ == Pool::Unavailable] {
        HttpReply reply;
        if (unavailable) reply.status = 503;
        if (done) done(std::move(reply));
      });
    }
  }

  std::unique_ptr<Ws> connect(const std::string& url, size_t max, WsHandlers on) override {
    return connectWith(url, max, std::move(on), {});
  }
  std::unique_ptr<Ws> connectWith(const std::string& url, size_t max, WsHandlers on, const Headers& headers) override {
    const auto dial = [url, max, headers](Platform& p, WsHandlers h) {
      return headers.empty() ? p.connect(url, max, std::move(h)) : p.connectWith(url, max, std::move(h), headers);
    };
    if (!youGameHost(onlineHost(url))) return dial(*p_, std::move(on));
    auto handle = std::make_unique<FaultSocket>(loop_);
    auto& state = *handle->state;
    std::weak_ptr<FaultSocket::State> weak = handle->state;
    state.handlers = std::move(on);
    if (fault_ == Pool::Slow) {
      std::weak_ptr<Platform> platform = p_;
      state.timer = loop_.after(delay_, [weak, platform, dial] {
        auto s = weak.lock();
        auto p = platform.lock();
        if (!s || !p) return;
        s->timer = 0;
        s->socket = dial(*p, std::move(s->handlers));
      });
    } else if (fault_ == Pool::Reset) {
      state.reset = true;
      WsHandlers inner;
      inner.open = [weak, loop = &loop_] {
        // A platform may open synchronously, before dial returns the handle.
        loop->post([weak] {
          if (auto s = weak.lock()) s->finish(1006, "test fault: connection reset", true, true);
        });
      };
      inner.message = [](std::string) {};
      inner.close = [weak](int code, std::string reason, bool failed) {
        if (auto s = weak.lock()) s->finish(code, std::move(reason), failed);
      };
      state.socket = dial(*p_, std::move(inner));
    } else {
      loop_.post([s = handle->state, unavailable = fault_ == Pool::Unavailable] {
        if (unavailable && s->handlers.refused) s->handlers.refused(503, "");
        s->finish(1006, unavailable ? "test fault: HTTP 503" : "test fault: unreachable", true);
      });
    }
    return handle;
  }

private:
  Loop& loop_;
  Pool fault_;
  int delay_;
};

inline void applyPool(std::unique_ptr<Platform>& platform, Loop& loop, const std::string& value) {
  Pool fault;
  int delay = 0;
  if (value == "block") fault = Pool::Block;
  else if (value == "5xx") fault = Pool::Unavailable;
  else if (value == "reset") fault = Pool::Reset;
  else if (value.size() > 4 && value.size() <= 10 && value.compare(0, 4, "slow") == 0 &&
           value.find_first_not_of("0123456789", 4) == std::string::npos) {
    fault = Pool::Slow;
    for (size_t i = 4; i < value.size(); ++i) delay = delay * 10 + (value[i] - '0');
  } else {
    platform->log("OMC_FAULT pool ignored");
    return;
  }
  platform = std::make_unique<PoolPlatform>(std::move(platform), loop, fault, delay);
  platform->log("OMC_FAULT pool " + value + " active");
}
}  // namespace testfault
}  // namespace ygonline
