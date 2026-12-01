// Ed25519 against RFC 8032 section 7.1 vectors (cross-checked with the `cryptography` package).
#include "macky/ed25519.hpp"

#include <cassert>
#include <string>

using namespace macky::ed25519;

static void Vector(const char* seed_hex, const std::string& msg, const char* pk_hex, const char* sig_hex) {
    Seed seed;
    assert(FromHex(seed_hex, seed.data(), 32));
    const PublicKey pk = PublicKeyFromSeed(seed);
    assert(ToHex(pk.data(), 32) == pk_hex);
    const Signature sig = Sign(seed, reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
    assert(ToHex(sig.data(), 64) == sig_hex);
    assert(Verify(pk, reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), sig));
    Signature bad = sig;
    bad[10] ^= 1;
    assert(!Verify(pk, reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), bad));
    const std::string other = msg + "x";
    assert(!Verify(pk, reinterpret_cast<const uint8_t*>(other.data()), other.size(), sig));
    PublicKey wrong = pk;
    wrong[0] ^= 1;
    assert(!Verify(wrong, reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), sig));
}

int main() {
    Vector("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", "",
           "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
           "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
    Vector("4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb", std::string(1, '\x72'),
           "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
           "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00");
    // Non-canonical S (S + L) must be rejected.
    {
        Seed seed{};
        seed[0] = 7;
        const PublicKey pk = PublicKeyFromSeed(seed);
        Signature sig = Sign(seed, reinterpret_cast<const uint8_t*>("m"), 1);
        assert(Verify(pk, reinterpret_cast<const uint8_t*>("m"), 1, sig));
        static const uint8_t L[32] = {0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10};
        unsigned carry = 0;
        for (int i = 0; i < 32; ++i) { const unsigned v = sig[32 + i] + L[i] + carry; sig[32 + i] = v & 255; carry = v >> 8; }
        assert(!Verify(pk, reinterpret_cast<const uint8_t*>("m"), 1, sig));
    }
    return 0;
}
