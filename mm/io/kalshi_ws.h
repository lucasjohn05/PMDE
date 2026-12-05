#pragma once

// One Kalshi websocket connection, kept up.
//
// IXWebSocket runs the socket and calls on_text on its own thread: that is
// the connection's I/O thread. A supervisor thread owns the connection's
// life. It dials with freshly signed headers (the signature covers a
// timestamp Kalshi allows 30 s of drift on, so IXWebSocket's own
// reconnect, which reuses headers, is off), sends the subscribe on open,
// and ends the session when asked (resync), when the socket closes, or
// when nothing arrives for read_timeout_ms (Kalshi pings after 10 s
// without data). Then it reports on_lost and dials again after a backoff.

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/types.h"
#include "io/kalshi_auth.h"

namespace mm::io {

// The docs' production host, and PMDE's.
inline constexpr const char* kProductionWsUrl = "wss://external-api-ws.kalshi.com/trade-api/ws/v2";
inline constexpr const char* kDemoWsUrl = "wss://external-api-ws.demo.kalshi.co/trade-api/ws/v2";
inline constexpr const char* kWsSignedPath = "/trade-api/ws/v2";

// The Origin header sent with the handshake: the URL's scheme as http(s)
// and its authority ("wss://h/p" -> "https://h"). IXWebSocket's default,
// "wss://h:443", is refused by Kalshi with 403 (decisions D37).
std::string origin_of(const std::string& url);

struct WsCallbacks {
    std::function<void(TimeMs now)> on_open;  // I/O thread, after the subscribe is sent
    std::function<void(const std::string& text, TimeMs now)> on_text;    // I/O thread
    std::function<void(const std::string& reason, TimeMs now)> on_lost;  // supervisor
    std::function<void(TimeMs now)> on_tick;  // supervisor, about once a second
};

struct WsOptions {
    TimeMs read_timeout_ms = 30000;
    TimeMs min_backoff_ms = 1000;
    TimeMs max_backoff_ms = 30000;
};

class KalshiWs {
  public:
    // `signer` may be null (tests against a local server); it must outlive
    // this object. `subscribe` is the JSON command sent on every open.
    KalshiWs(std::string url, const Signer* signer, std::string subscribe, WsCallbacks callbacks,
             WsOptions options = {});
    ~KalshiWs();
    KalshiWs(const KalshiWs&) = delete;
    KalshiWs& operator=(const KalshiWs&) = delete;

    void start();
    void stop();  // joins; no callback runs after it returns

    // Ends the current session; the supervisor reconnects. Any thread,
    // including from on_text.
    void resync(const std::string& reason);

    std::uint64_t sessions() const { return sessions_.load(); }

  private:
    void supervise();
    void end_session(const std::string& reason);

    const std::string url_;
    const Signer* signer_;
    const std::string subscribe_;
    const WsCallbacks cb_;
    const WsOptions opt_;

    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stopping_ = false;
    bool ended_ = false;
    std::string end_reason_;
    std::atomic<TimeMs> last_rx_{0};
    std::atomic<std::uint64_t> sessions_{0};
};

}  // namespace mm::io
