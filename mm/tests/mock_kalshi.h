#pragma once

// A local HTTP server standing in for Kalshi, for io tests. It records
// every request and answers from a route table keyed by "METHOD /path"
// (the query string is not part of the key).

#include <ixwebsocket/IXHttpServer.h>

#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace mm::test {

struct SeenRequest {
    std::string method;
    std::string uri;  // path and query
    std::map<std::string, std::string> headers;
    std::string body;
};

class MockKalshi {
  public:
    MockKalshi() {
        // Port 0 is not reported back, so try ports until one is free.
        for (int port = 23000 + static_cast<int>(::getpid() % 2000); port < 30000; port += 7) {
            server_ = std::make_unique<ix::HttpServer>(port, "127.0.0.1");
            if (server_->listen().first) {
                port_ = port;
                break;
            }
        }
        if (port_ == 0) {
            throw std::runtime_error("MockKalshi: no free port");
        }
        server_->setOnConnectionCallback([this](ix::HttpRequestPtr req,
                                                std::shared_ptr<ix::ConnectionState>) {
            std::lock_guard lock(mu_);
            SeenRequest seen{req->method, req->uri, {}, req->body};
            for (const auto& [k, v] : req->headers) {
                seen.headers[k] = v;
            }
            seen_.push_back(seen);
            const std::string key = req->method + " " + req->uri.substr(0, req->uri.find('?'));
            auto it = routes_.find(key);
            if (it == routes_.end() || it->second.empty()) {
                return std::make_shared<ix::HttpResponse>(404, "Not Found", ix::HttpErrorCode::Ok,
                                                          ix::WebSocketHttpHeaders{},
                                                          R"({"error":"no route"})");
            }
            auto [status, body] = it->second.front();
            if (it->second.size() > 1) {
                it->second.erase(it->second.begin());  // the last answer repeats
            }
            ix::WebSocketHttpHeaders h;
            h["Content-Type"] = "application/json";
            return std::make_shared<ix::HttpResponse>(status, "", ix::HttpErrorCode::Ok, h, body);
        });
        server_->start();
    }
    ~MockKalshi() { server_->stop(); }

    // Answers for "METHOD /trade-api/v2/...", in order; the last repeats.
    void route(const std::string& key, int status, std::string body) {
        std::lock_guard lock(mu_);
        routes_[key].emplace_back(status, std::move(body));
    }

    std::vector<SeenRequest> seen() {
        std::lock_guard lock(mu_);
        return seen_;
    }

    std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/trade-api/v2";
    }

  private:
    std::unique_ptr<ix::HttpServer> server_;
    int port_ = 0;
    std::mutex mu_;
    std::map<std::string, std::vector<std::pair<int, std::string>>> routes_;
    std::vector<SeenRequest> seen_;
};

}  // namespace mm::test
