#include "io/kalshi_auth.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace mm::io {

struct Signer::Key {
    EVP_PKEY* pkey = nullptr;
    ~Key() { EVP_PKEY_free(pkey); }
};

namespace {

struct BioFree {
    void operator()(BIO* b) const { BIO_free(b); }
};
struct MdCtxFree {
    void operator()(EVP_MD_CTX* c) const { EVP_MD_CTX_free(c); }
};

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

}  // namespace

std::optional<Credentials> credentials_from_env() {
    Credentials c{env("KALSHI_KEY_ID"), env("KALSHI_KEY_PATH")};
    if (c.key_id.empty() || c.key_path.empty()) {
        return std::nullopt;
    }
    return c;
}

std::string signing_message(TimeMs ts, std::string_view method, std::string_view path) {
    const std::size_t q = path.find('?');
    std::string out = std::to_string(ts);
    out += method;
    out += path.substr(0, q);
    return out;
}

std::string base64(std::string_view bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3), '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                  reinterpret_cast<const unsigned char*>(bytes.data()),
                                  static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(n));
    return out;
}

Signer::Signer(Credentials credentials)
    : key_id_(std::move(credentials.key_id)), key_(std::make_unique<Key>()) {
    std::unique_ptr<BIO, BioFree> bio(BIO_new_file(credentials.key_path.c_str(), "r"));
    if (!bio) {
        throw std::runtime_error("cannot open the Kalshi key file " + credentials.key_path);
    }
    key_->pkey = PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr);
    if (!key_->pkey || EVP_PKEY_base_id(key_->pkey) != EVP_PKEY_RSA) {
        throw std::runtime_error("no RSA private key in " + credentials.key_path);
    }
}

Signer::~Signer() = default;
Signer::Signer(Signer&&) noexcept = default;
Signer& Signer::operator=(Signer&&) noexcept = default;

std::string Signer::sign(std::string_view message) const {
    std::unique_ptr<EVP_MD_CTX, MdCtxFree> ctx(EVP_MD_CTX_new());
    EVP_PKEY_CTX* pctx = nullptr;  // owned by ctx
    std::size_t len = 0;
    const auto* msg = reinterpret_cast<const unsigned char*>(message.data());
    if (!ctx || EVP_DigestSignInit(ctx.get(), &pctx, EVP_sha256(), nullptr, key_->pkey) != 1 ||
        EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PSS_PADDING) != 1 ||
        EVP_PKEY_CTX_set_rsa_pss_saltlen(pctx, RSA_PSS_SALTLEN_DIGEST) != 1 ||
        EVP_PKEY_CTX_set_rsa_mgf1_md(pctx, EVP_sha256()) != 1 ||
        EVP_DigestSign(ctx.get(), nullptr, &len, msg, message.size()) != 1) {
        throw std::runtime_error("RSA-PSS signing setup failed");
    }
    std::string sig(len, '\0');
    if (EVP_DigestSign(ctx.get(), reinterpret_cast<unsigned char*>(sig.data()), &len, msg,
                       message.size()) != 1) {
        throw std::runtime_error("RSA-PSS signing failed");
    }
    sig.resize(len);
    return base64(sig);
}

Headers Signer::headers(TimeMs now, std::string_view method, std::string_view path) const {
    return {{"KALSHI-ACCESS-KEY", key_id_},
            {"KALSHI-ACCESS-TIMESTAMP", std::to_string(now)},
            {"KALSHI-ACCESS-SIGNATURE", sign(signing_message(now, method, path))}};
}

}  // namespace mm::io
