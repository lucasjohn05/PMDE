#include "io/kalshi_auth.h"

#include <gtest/gtest.h>

#include <cstdlib>

#include "test_keys.h"

namespace mm::io {
namespace {

TEST(KalshiAuth, SigningMessageDropsTheQuery) {
    EXPECT_EQ(signing_message(1700000000123, "GET", "/trade-api/v2/portfolio/positions?limit=5"),
              "1700000000123GET/trade-api/v2/portfolio/positions");
    EXPECT_EQ(signing_message(1, "DELETE", "/trade-api/v2/portfolio/events/orders/abc"),
              "1DELETE/trade-api/v2/portfolio/events/orders/abc");
}

TEST(KalshiAuth, Base64) {
    EXPECT_EQ(base64(""), "");
    EXPECT_EQ(base64("f"), "Zg==");
    EXPECT_EQ(base64("fo"), "Zm8=");
    EXPECT_EQ(base64("foo"), "Zm9v");
    EXPECT_EQ(base64("foobar"), "Zm9vYmFy");
}

TEST(KalshiAuth, SignsWithRsaPssSha256BothKeyFormats) {
    for (bool pkcs1 : {false, true}) {
        test::TestKey key(pkcs1);
        Signer signer({"key-id", key.path()});
        const std::string msg = signing_message(1700000000123, "GET", "/trade-api/v2/x");
        const std::string a = signer.sign(msg);
        EXPECT_EQ(a.size(), 344u) << "a 2048-bit signature is 256 bytes, 344 in base64";
        EXPECT_TRUE(key.verify(msg, a));
        EXPECT_FALSE(key.verify(msg + "x", a));
        EXPECT_NE(signer.sign(msg), a) << "PSS is randomized";
    }
}

TEST(KalshiAuth, Headers) {
    test::TestKey key;
    Signer signer({"key-id", key.path()});
    const Headers h = signer.headers(42, "POST", "/trade-api/v2/portfolio/events/orders");
    ASSERT_EQ(h.size(), 3u);
    EXPECT_EQ(h[0], (std::pair<std::string, std::string>{"KALSHI-ACCESS-KEY", "key-id"}));
    EXPECT_EQ(h[1], (std::pair<std::string, std::string>{"KALSHI-ACCESS-TIMESTAMP", "42"}));
    EXPECT_EQ(h[2].first, "KALSHI-ACCESS-SIGNATURE");
    EXPECT_TRUE(key.verify("42POST/trade-api/v2/portfolio/events/orders", h[2].second));
}

TEST(KalshiAuth, BadKeyFileNamesThePathOnly) {
    try {
        Signer s({"id", "/nonexistent/kalshi.pem"});
        FAIL();
    } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("/nonexistent/kalshi.pem"), std::string::npos);
    }
    EXPECT_THROW(Signer({"id", MM_SOURCE_DIR "/README.md"}), std::runtime_error);
}

TEST(KalshiAuth, CredentialsFromEnv) {
    unsetenv("KALSHI_KEY_ID");
    unsetenv("KALSHI_KEY_PATH");
    EXPECT_FALSE(credentials_from_env());
    setenv("KALSHI_KEY_ID", "abc", 1);
    EXPECT_FALSE(credentials_from_env());
    setenv("KALSHI_KEY_PATH", "/k.pem", 1);
    auto c = credentials_from_env();
    ASSERT_TRUE(c);
    EXPECT_EQ(c->key_id, "abc");
    EXPECT_EQ(c->key_path, "/k.pem");
    unsetenv("KALSHI_KEY_ID");
    unsetenv("KALSHI_KEY_PATH");
}

}  // namespace
}  // namespace mm::io
