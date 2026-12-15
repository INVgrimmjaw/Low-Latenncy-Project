#include "gateway/signer.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/pem.h>

#include <cstdio>
#include <vector>

namespace trade {

namespace {

struct PkeyDeleter {
  void operator()(EVP_PKEY* p) const noexcept { EVP_PKEY_free(p); }
};
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;

std::string base64(const unsigned char* data, std::size_t len) {
  std::string out(4 * ((len + 2) / 3) + 1, '\0');
  const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(len));
  out.resize(static_cast<std::size_t>(n));
  return out;
}

std::vector<unsigned char> unbase64(const std::string& s) {
  std::vector<unsigned char> out(3 * s.size() / 4 + 1);
  const int n = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(s.data()), static_cast<int>(s.size()));
  if (n < 0) return {};
  std::size_t len = static_cast<std::size_t>(n);
  for (auto it = s.rbegin(); it != s.rend() && *it == '='; ++it) --len;  // DecodeBlock keeps padding bytes
  out.resize(len);
  return out;
}

class Ed25519Signer final : public Signer {
 public:
  explicit Ed25519Signer(PkeyPtr key) : key_(std::move(key)) {}

  std::string sign(std::string_view payload) const override {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    unsigned char sig[64];
    std::size_t sig_len = sizeof sig;
    const bool ok = ctx != nullptr && EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key_.get()) == 1 &&
                    EVP_DigestSign(ctx, sig, &sig_len, reinterpret_cast<const unsigned char*>(payload.data()),
                                   payload.size()) == 1;
    EVP_MD_CTX_free(ctx);
    return ok ? base64(sig, sig_len) : std::string();
  }
  bool is_ed25519() const noexcept override { return true; }

 private:
  PkeyPtr key_;
};

class HmacSigner final : public Signer {
 public:
  explicit HmacSigner(std::string secret) : secret_(std::move(secret)) {}

  std::string sign(std::string_view payload) const override {
    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    HMAC(EVP_sha256(), secret_.data(), static_cast<int>(secret_.size()),
         reinterpret_cast<const unsigned char*>(payload.data()), payload.size(), mac, &mac_len);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(mac_len * 2, '0');
    for (unsigned int i = 0; i < mac_len; ++i) {
      out[2 * i] = kHex[mac[i] >> 4];
      out[2 * i + 1] = kHex[mac[i] & 0xF];
    }
    return out;
  }
  bool is_ed25519() const noexcept override { return false; }

 private:
  std::string secret_;
};

}  // namespace

std::unique_ptr<Signer> Signer::ed25519_from_pem(const std::string& path, std::string* error) {
  FILE* f = std::fopen(path.c_str(), "r");
  if (f == nullptr) {
    if (error != nullptr) *error = "cannot open private key file " + path;
    return nullptr;
  }
  PkeyPtr key(PEM_read_PrivateKey(f, nullptr, nullptr, nullptr));
  std::fclose(f);
  if (!key || EVP_PKEY_get_id(key.get()) != EVP_PKEY_ED25519) {
    if (error != nullptr) *error = "not an unencrypted Ed25519 private key: " + path;
    return nullptr;
  }
  return std::make_unique<Ed25519Signer>(std::move(key));
}

std::unique_ptr<Signer> Signer::ed25519_from_raw(const unsigned char* seed32) {
  PkeyPtr key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed32, 32));
  if (!key) return nullptr;
  return std::make_unique<Ed25519Signer>(std::move(key));
}

std::unique_ptr<Signer> Signer::hmac_sha256(std::string secret) {
  return std::make_unique<HmacSigner>(std::move(secret));
}

bool ed25519_verify_with_seed(const unsigned char* seed32, std::string_view payload, const std::string& sig_b64) {
  PkeyPtr priv(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed32, 32));
  if (!priv) return false;
  unsigned char pub[32];
  std::size_t pub_len = sizeof pub;
  if (EVP_PKEY_get_raw_public_key(priv.get(), pub, &pub_len) != 1) return false;
  PkeyPtr pk(EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub, pub_len));
  const auto sig = unbase64(sig_b64);
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  const bool ok = ctx != nullptr && pk && EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, pk.get()) == 1 &&
                  EVP_DigestVerify(ctx, sig.data(), sig.size(), reinterpret_cast<const unsigned char*>(payload.data()),
                                   payload.size()) == 1;
  EVP_MD_CTX_free(ctx);
  return ok;
}

}  // namespace trade
