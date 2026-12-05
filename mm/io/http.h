#pragma once

// A minimal blocking HTTP client over libcurl. One per thread: it reuses
// one connection, and libcurl easy handles are not thread-safe.

#include <memory>
#include <stdexcept>
#include <string>

#include "io/kalshi_auth.h"

namespace mm::io {

struct HttpResponse {
    long status = 0;
    std::string body;
};

// The request never got an HTTP response (DNS, connect, TLS, timeout).
struct HttpError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class HttpClient {
  public:
    explicit HttpClient(long timeout_ms = 10000);
    ~HttpClient();
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    // method is GET, POST or DELETE. A non-empty body is sent as JSON.
    HttpResponse send(const std::string& method, const std::string& url, const Headers& headers,
                      const std::string& body = "");

  private:
    struct Handle;
    std::unique_ptr<Handle> h_;
    long timeout_ms_;
};

}  // namespace mm::io
