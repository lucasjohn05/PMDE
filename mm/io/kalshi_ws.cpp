#include "io/kalshi_ws.h"

#include <ixwebsocket/IXWebSocket.h>

#include <algorithm>
#include <random>
#include <stdexcept>

#include "io/kalshi_rest.h"  // system_clock_ms

namespace mm::io {

std::string origin_of(const std::string& url) {
    const std::size_t sep = url.find("://");
    if (sep == std::string::npos) {
        throw std::invalid_argument("not a URL: " + url);
    }
    const std::string scheme = url.substr(0, sep);
    if (scheme != "ws" && scheme != "wss") {
        throw std::invalid_argument("not a websocket URL: " + url);
    }
    const std::size_t end = url.find('/', sep + 3);
    return (scheme == "wss" ? "https" : "http") + url.substr(sep, end - sep);
}

KalshiWs::KalshiWs(std::string url, const Signer* signer, std::string subscribe,
                   WsCallbacks callbacks, WsOptions options)
    : url_(std::move(url)),
      signer_(signer),
      subscribe_(std::move(subscribe)),
      cb_(std::move(callbacks)),
      opt_(options) {}

KalshiWs::~KalshiWs() { stop(); }

void KalshiWs::start() {
    std::lock_guard lock(mu_);
    if (!thread_.joinable()) {
        stopping_ = false;
        thread_ = std::thread([this] { supervise(); });
    }
}

void KalshiWs::stop() {
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void KalshiWs::resync(const std::string& reason) { end_session(reason); }

void KalshiWs::end_session(const std::string& reason) {
    {
        std::lock_guard lock(mu_);
        if (ended_) {
            return;  // the first reason wins
        }
        ended_ = true;
        end_reason_ = reason;
    }
    cv_.notify_all();
}

void KalshiWs::supervise() {
    std::mt19937 jitter(std::random_device{}());
    TimeMs backoff = opt_.min_backoff_ms;
    for (;;) {
        {
            std::lock_guard lock(mu_);
            if (stopping_) {
                return;
            }
            ended_ = false;
            end_reason_.clear();
        }
        ix::WebSocket ws;
        ws.setUrl(url_);
        ws.disableAutomaticReconnection();
        ws.setPingInterval(10);
        ix::WebSocketHttpHeaders h;
        h["Origin"] = origin_of(url_);
        if (signer_) {
            for (auto& [k, v] : signer_->headers(system_clock_ms(), "GET", kWsSignedPath)) {
                h[k] = v;
            }
        }
        ws.setExtraHeaders(h);
        std::atomic<bool> opened{false};
        ws.setOnMessageCallback([&](const ix::WebSocketMessagePtr& msg) {
            const TimeMs now = system_clock_ms();
            last_rx_ = now;
            switch (msg->type) {
                case ix::WebSocketMessageType::Open:
                    opened = true;
                    ++sessions_;
                    ws.send(subscribe_);
                    if (cb_.on_open) {
                        cb_.on_open(now);
                    }
                    break;
                case ix::WebSocketMessageType::Message:
                    if (cb_.on_text) {
                        cb_.on_text(msg->str, now);
                    }
                    break;
                case ix::WebSocketMessageType::Close:
                    end_session("closed " + std::to_string(msg->closeInfo.code) + " " +
                                msg->closeInfo.reason);
                    break;
                case ix::WebSocketMessageType::Error:
                    end_session("error " + std::to_string(msg->errorInfo.http_status) + " " +
                                msg->errorInfo.reason);
                    break;
                default:
                    break;  // ping, pong, fragment: last_rx_ is enough
            }
        });
        const TimeMs started = system_clock_ms();
        last_rx_ = started;
        ws.start();
        std::string reason;
        {
            std::unique_lock lock(mu_);
            while (!stopping_ && !ended_) {
                cv_.wait_for(lock, std::chrono::seconds(1));
                const TimeMs now = system_clock_ms();
                if (!stopping_ && !ended_ && now - last_rx_ > opt_.read_timeout_ms) {
                    ended_ = true;
                    end_reason_ = "read_timeout";
                }
                if (!stopping_ && !ended_ && cb_.on_tick) {
                    lock.unlock();
                    cb_.on_tick(now);
                    lock.lock();
                }
            }
            reason = stopping_ ? "stopped" : end_reason_;
        }
        ws.stop();  // joins IXWebSocket's thread: no on_text after this
        if (cb_.on_lost) {
            cb_.on_lost(reason, system_clock_ms());
        }
        // Back off, more each time a session fails fast, with jitter.
        const TimeMs lived = system_clock_ms() - started;
        backoff = opened && lived > 60000 ? opt_.min_backoff_ms
                                          : std::min(backoff * 2, opt_.max_backoff_ms);
        std::uniform_int_distribution<TimeMs> spread(backoff / 2, backoff);
        std::unique_lock lock(mu_);
        cv_.wait_for(lock, std::chrono::milliseconds(spread(jitter)), [this] { return stopping_; });
    }
}

}  // namespace mm::io
