#pragma once

// Kalshi request signing.
//
// Every authenticated request carries three headers: the API key id, a
// timestamp in Unix ms, and an RSA-PSS (SHA-256, MGF1 SHA-256, salt length
// = digest length) signature, base64, of timestamp + METHOD + path. The
// path includes /trade-api/v2 and excludes the query string. Kalshi
// rejects a timestamp more than 30 s off its clock. The websocket handshake
// signs "GET" and /trade-api/ws/v2 the same way. (docs.kalshi.com, API
// keys; PMDE's internal/kalshi/auth.go signs the same way and works live.)
//
// The key id and key path come from KALSHI_KEY_ID and KALSHI_KEY_PATH, the
// names PMDE uses. Neither, nor the key, is ever logged.

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/types.h"

namespace mm::io {

struct Credentials {
    std::string key_id;
    std::string key_path;
};

// KALSHI_KEY_ID and KALSHI_KEY_PATH, or nullopt if either is unset or empty.
std::optional<Credentials> credentials_from_env();

using Headers = std::vector<std::pair<std::string, std::string>>;

// timestamp + METHOD + path, with any query string removed.
std::string signing_message(TimeMs ts, std::string_view method, std::string_view path);

std::string base64(std::string_view bytes);

class Signer {
  public:
    // Loads the RSA private key (PEM, PKCS#1 or PKCS#8). Throws
    // std::runtime_error naming the path, never the key, on failure.
    explicit Signer(Credentials credentials);
    ~Signer();
    Signer(Signer&&) noexcept;
    Signer& operator=(Signer&&) noexcept;
    Signer(const Signer&) = delete;
    Signer& operator=(const Signer&) = delete;

    // The base64 RSA-PSS signature of `message`. Randomized: two calls give
    // different signatures, both valid.
    std::string sign(std::string_view message) const;

    // KALSHI-ACCESS-KEY, KALSHI-ACCESS-TIMESTAMP, KALSHI-ACCESS-SIGNATURE.
    Headers headers(TimeMs now, std::string_view method, std::string_view path) const;

  private:
    struct Key;
    std::string key_id_;
    std::unique_ptr<Key> key_;
};

}  // namespace mm::io
