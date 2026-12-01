// Ed25519 (RFC 8032) signatures, used to sign and verify the published seed packages
// (version.json). Derived from TweetNaCl (public domain, D. J. Bernstein et al.); SHA-512 comes
// from CommonCrypto. Verify also rejects non-canonical S (S >= L). Not constant-time hardened
// beyond what TweetNaCl gives: the private key only lives in the maintainer's publishing tool.
#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace macky::ed25519 {

using PublicKey = std::array<uint8_t, 32>;
using Seed = std::array<uint8_t, 32>;
using Signature = std::array<uint8_t, 64>;

PublicKey PublicKeyFromSeed(const Seed& seed);
Signature Sign(const Seed& seed, const uint8_t* msg, size_t len);
bool Verify(const PublicKey& pk, const uint8_t* msg, size_t len, const Signature& sig);

// Lowercase hex helpers; FromHex returns false on wrong length or non-hex.
std::string ToHex(const uint8_t* data, size_t len);
bool FromHex(const std::string& hex, uint8_t* out, size_t len);

}  // namespace macky::ed25519
