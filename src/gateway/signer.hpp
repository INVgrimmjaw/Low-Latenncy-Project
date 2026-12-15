#pragma once
// Request signing for the Binance API.
//   Ed25519: signature = base64(Ed25519(private_key, payload)). Required for
//            WebSocket API session logon (sign once, then trade unsigned).
//   HMAC:    signature = hex(HMAC-SHA256(secret, payload)), sent per request.

#include <memory>
#include <string>
#include <string_view>

namespace trade {

class Signer {
 public:
  virtual ~Signer() = default;
  virtual std::string sign(std::string_view payload) const = 0;
  virtual bool is_ed25519() const noexcept = 0;

  // Loads a PKCS#8 PEM Ed25519 private key (as made by `openssl genpkey -algorithm ed25519`).
  static std::unique_ptr<Signer> ed25519_from_pem(const std::string& path, std::string* error = nullptr);
  // Raw 32-byte Ed25519 seed (tests).
  static std::unique_ptr<Signer> ed25519_from_raw(const unsigned char* seed32);
  static std::unique_ptr<Signer> hmac_sha256(std::string secret);
};

// Verifies a base64 Ed25519 signature with the public half of a raw seed (tests).
bool ed25519_verify_with_seed(const unsigned char* seed32, std::string_view payload, const std::string& sig_b64);

}  // namespace trade
