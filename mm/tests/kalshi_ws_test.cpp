#include "io/kalshi_ws.h"

#include <gtest/gtest.h>
#include <ixwebsocket/IXWebSocketServer.h>
#include <unistd.h>

#include <mutex>
#include <thread>

#include "test_keys.h"

namespace mm::io {
namespace {

using namespace std::chrono_literals;

// A local websocket server standing in for Kalshi.
struct MockWs {
    std::unique_ptr<ix::WebSocketServer> server;
    int port = 0;
    std::mutex mu;
    std::vector<std::map<std::string, std::string>> handshakes;
    std::vector<std::string> received;
    bool silent = false;  // send nothing after the subscribe

    MockWs() {
        for (int p = 31000 + static_cast<int>(::getpid() % 2000); p < 40000; p += 7) {
            server = std::make_unique<ix::WebSocketServer>(p, "127.0.0.1");
            if (server->listen().first) {
                port = p;
                break;
            }
        }
        server->setOnClientMessageCallback([this](std::shared_ptr<ix::ConnectionState>,
                                                  ix::WebSocket& ws,
                                                  const ix::WebSocketMessagePtr& msg) {
            std::lock_guard lock(mu);
            if (msg->type == ix::WebSocketMessageType::Open) {
                std::map<std::string, std::string> h;
                for (const auto& [k, v] : msg->openInfo.headers) {
                    h[k] = v;
                }
                handshakes.push_back(h);
            } else if (msg->type == ix::WebSocketMessageType::Message) {
                received.push_back(msg->str);
                if (!silent) {
                    ws.send(
                        R"({"type":"orderbook_snapshot","sid":1,"seq":1,"msg":{"market_ticker":"M"}})");
                }
            }
        });
        server->start();
    }
    ~MockWs() { server->stop(); }

    void drop_clients() {
        for (const auto& c : server->getClients()) {
            c->close();
        }
    }
    std::string url() const {
        return "ws://127.0.0.1:" + std::to_string(port) + "/trade-api/ws/v2";
    }
};

// Polls `done` for up to `limit`.
template <typename F>
bool eventually(F done, std::chrono::milliseconds limit = 5000ms) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(10ms);
    }
    return done();
}

struct Seen {
    std::mutex mu;
    int opens = 0;
    std::vector<std::string> texts;
    std::vector<std::string> lost;
    int count_opens() {
        std::lock_guard l(mu);
        return opens;
    }
    std::size_t count_texts() {
        std::lock_guard l(mu);
        return texts.size();
    }
    std::vector<std::string> lost_reasons() {
        std::lock_guard l(mu);
        return lost;
    }
};

WsCallbacks callbacks(Seen& s, std::function<void()> on_text_extra = {}) {
    return {[&s](TimeMs) {
                std::lock_guard l(s.mu);
                ++s.opens;
            },
            [&s, on_text_extra](const std::string& t, TimeMs) {
                {
                    std::lock_guard l(s.mu);
                    s.texts.push_back(t);
                }
                if (on_text_extra) {
                    on_text_extra();
                }
            },
            [&s](const std::string& why, TimeMs) {
                std::lock_guard l(s.mu);
                s.lost.push_back(why);
            },
            {}};
}

const WsOptions kFast{30000, 50, 200};

TEST(KalshiWs, SignsEveryDialSubscribesAndReconnects) {
    test::TestKey key;
    const Signer signer({"key-id", key.path()});
    MockWs server;
    Seen seen;
    KalshiWs ws(server.url(), &signer, R"({"id":1,"cmd":"subscribe"})", callbacks(seen), kFast);
    ws.start();
    ASSERT_TRUE(eventually([&] { return seen.count_texts() >= 1; }));
    server.drop_clients();
    ASSERT_TRUE(eventually([&] { return seen.count_opens() >= 2 && seen.count_texts() >= 2; }));
    ws.stop();
    EXPECT_GE(ws.sessions(), 2u);
    const auto lost = seen.lost_reasons();
    ASSERT_GE(lost.size(), 2u);
    EXPECT_EQ(lost[0].rfind("closed", 0), 0u) << lost[0];
    EXPECT_EQ(lost.back(), "stopped");
    std::lock_guard lock(server.mu);
    ASSERT_GE(server.handshakes.size(), 2u);
    for (const auto& h : server.handshakes) {
        EXPECT_EQ(h.at("KALSHI-ACCESS-KEY"), "key-id");
        EXPECT_TRUE(key.verify(h.at("KALSHI-ACCESS-TIMESTAMP") + "GET/trade-api/ws/v2",
                               h.at("KALSHI-ACCESS-SIGNATURE")));
    }
    for (const auto& h : server.handshakes) {
        EXPECT_EQ(h.at("Origin"), "http://127.0.0.1:" + std::to_string(server.port));
    }
    EXPECT_EQ(server.received.at(0), R"({"id":1,"cmd":"subscribe"})");
    EXPECT_EQ(server.received.at(1), R"({"id":1,"cmd":"subscribe"})") << "again on every open";
}

TEST(KalshiWs, OriginIsHttpsNotTheWebsocketUrl) {
    EXPECT_EQ(origin_of(kProductionWsUrl), "https://external-api-ws.kalshi.com");
    EXPECT_EQ(origin_of(kDemoWsUrl), "https://external-api-ws.demo.kalshi.co");
    EXPECT_EQ(origin_of("ws://127.0.0.1:31000/trade-api/ws/v2"), "http://127.0.0.1:31000");
    EXPECT_EQ(origin_of("wss://h"), "https://h");
    EXPECT_THROW(origin_of("https://h/x"), std::invalid_argument);
    EXPECT_THROW(origin_of("h/x"), std::invalid_argument);
}

TEST(KalshiWs, ResyncFromTheMessageThreadReconnects) {
    MockWs server;
    Seen seen;
    std::unique_ptr<KalshiWs> ws;
    std::atomic<bool> once{false};
    ws = std::make_unique<KalshiWs>(server.url(), nullptr, "{}",
                                    callbacks(seen,
                                              [&] {
                                                  if (!once.exchange(true)) {
                                                      ws->resync("seq_gap");
                                                  }
                                              }),
                                    kFast);
    ws->start();
    ASSERT_TRUE(eventually([&] { return seen.count_opens() >= 2; }));
    ws->stop();
    EXPECT_EQ(seen.lost_reasons().at(0), "seq_gap");
}

TEST(KalshiWs, ReadTimeout) {
    MockWs server;
    server.silent = true;
    Seen seen;
    KalshiWs ws(server.url(), nullptr, "{}", callbacks(seen), WsOptions{1500, 50, 200});
    ws.start();
    ASSERT_TRUE(eventually([&] { return !seen.lost_reasons().empty(); }, 6000ms));
    ws.stop();
    EXPECT_EQ(seen.lost_reasons().at(0), "read_timeout");
}

TEST(KalshiWs, StopsWhileItCannotConnect) {
    Seen seen;
    KalshiWs ws("ws://127.0.0.1:9/trade-api/ws/v2", nullptr, "{}", callbacks(seen), kFast);
    ws.start();
    ASSERT_TRUE(eventually([&] { return !seen.lost_reasons().empty(); }));
    ws.stop();
    EXPECT_EQ(seen.count_opens(), 0);
}

}  // namespace
}  // namespace mm::io
