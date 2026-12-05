#pragma once

// A throwaway RSA key for tests, written to a temporary PEM file, and a
// verifier for Kalshi's signature scheme that is independent of
// io/kalshi_auth.cpp's signing code path (it checks the salt length
// strictly).

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <unistd.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace mm::test {

class TestKey {
  public:
    // pkcs1: write "RSA PRIVATE KEY" (traditional) instead of PKCS#8.
    explicit TestKey(bool pkcs1 = false) : pkey_(EVP_RSA_gen(2048)) {
        if (!pkey_) {
            throw std::runtime_error("EVP_RSA_gen failed");
        }
        char name[] = "/tmp/mm_test_key_XXXXXX";
        const int fd = mkstemp(name);
        if (fd < 0) {
            throw std::runtime_error("mkstemp failed");
        }
        close(fd);
        path_ = name;
        BIO* bio = BIO_new_file(path_.c_str(), "w");
        const int ok = bio && (pkcs1 ? PEM_write_bio_PrivateKey_traditional(
                                           bio, pkey_, nullptr, nullptr, 0, nullptr, nullptr)
                                     : PEM_write_bio_PrivateKey(bio, pkey_, nullptr, nullptr, 0,
                                                                nullptr, nullptr));
        BIO_free(bio);
        if (ok != 1) {
            throw std::runtime_error("PEM write failed");
        }
    }
    ~TestKey() {
        EVP_PKEY_free(pkey_);
        std::remove(path_.c_str());
    }
    TestKey(const TestKey&) = delete;
    TestKey& operator=(const TestKey&) = delete;

    const std::string& path() const { return path_; }

    // True if `sig_b64` is a valid RSA-PSS/SHA-256 signature of `message`
    // with MGF1 SHA-256 and a 32-byte salt.
    bool verify(const std::string& message, const std::string& sig_b64) const {
        std::vector<unsigned char> sig(sig_b64.size());
        const int n =
            EVP_DecodeBlock(sig.data(), reinterpret_cast<const unsigned char*>(sig_b64.data()),
                            static_cast<int>(sig_b64.size()));
        if (n < 0) {
            return false;
        }
        // EVP_DecodeBlock counts each '=' of padding as a zero byte.
        std::size_t pad = 0;
        for (auto it = sig_b64.rbegin(); it != sig_b64.rend() && *it == '='; ++it) {
            ++pad;
        }
        const std::size_t len = static_cast<std::size_t>(n) - pad;
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        EVP_PKEY_CTX* pctx = nullptr;
        bool ok = EVP_DigestVerifyInit(ctx, &pctx, EVP_sha256(), nullptr, pkey_) == 1 &&
                  EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) == 1 &&
                  EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, 32) == 1 &&
                  EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, EVP_sha256()) == 1 &&
                  EVP_DigestVerify(ctx, sig.data(), len,
                                   reinterpret_cast<const unsigned char*>(message.data()),
                                   message.size()) == 1;
        EVP_MD_CTX_free(ctx);
        return ok;
    }

  private:
    EVP_PKEY* pkey_;
    std::string path_;
};

}  // namespace mm::test
