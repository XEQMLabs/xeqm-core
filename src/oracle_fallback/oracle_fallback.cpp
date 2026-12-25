#include "oracle_fallback.h"

#include <cstring>
#include <vector>

extern "C" {
#include "crypto/keccak.h"
}

namespace oracle_fallback {

namespace {

    // EIP-712 type strings. These are the preimages keccak256'd into the typehashes;
    // they must match AttestationGateV5.sol and sidecar/src/crypto.rs exactly.
    constexpr char DOMAIN_TYPEHASH_SRC[] =
            "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)";
    constexpr char ATTESTATION_TYPEHASH_SRC[] =
            "Attestation(bytes32 typeId,bytes32 payloadHash,uint256 dutyId,uint64 timestamp,bytes32 "
            "nonce)";
    constexpr char DOMAIN_NAME[] = "EXIOM Oracle";
    constexpr char DOMAIN_VERSION[] = "1";
    constexpr char FALLBACK_TYPE_STR[] = "xeqm.fallback.v1";

    hash32 keccak256(const uint8_t* in, size_t inlen) {
        hash32 out{};
        keccak(in, inlen, out.data(), out.size());
        return out;
    }

    // keccak256 of a C string literal's bytes, excluding the terminating NUL.
    template <size_t N>
    hash32 keccak256(const char (&s)[N]) {
        return keccak256(reinterpret_cast<const uint8_t*>(s), N - 1);
    }

    // A big-endian uint256 word holding a u64 (right-aligned in 32 bytes).
    void word_u64(uint64_t value, uint8_t out[32]) {
        std::memset(out, 0, 32);
        for (int i = 0; i < 8; i++)
            out[31 - i] = static_cast<uint8_t>(value >> (8 * i));
    }

    // A uint256 word holding a 20-byte address (right-aligned, 12 leading zero bytes).
    void word_address(const uint8_t gate[GATE_ADDR_LEN], uint8_t out[32]) {
        std::memset(out, 0, 32);
        std::memcpy(out + 12, gate, GATE_ADDR_LEN);
    }

}  // namespace

hash32 fallback_type_id() {
    return keccak256(FALLBACK_TYPE_STR);
}

std::array<uint8_t, 96> encode_fallback_payload(
        const hash32& prev_tip, uint64_t height, uint64_t not_after) {
    std::array<uint8_t, 96> out{};
    std::memcpy(out.data(), prev_tip.data(), 32);
    word_u64(height, out.data() + 32);
    word_u64(not_after, out.data() + 64);
    return out;
}

hash32 fallback_payload_hash(const hash32& prev_tip, uint64_t height, uint64_t not_after) {
    auto payload = encode_fallback_payload(prev_tip, height, not_after);
    return keccak256(payload.data(), payload.size());
}

hash32 exiom_domain_separator(uint64_t chain_id, const uint8_t gate[GATE_ADDR_LEN]) {
    uint8_t buf[160];
    auto dth = keccak256(DOMAIN_TYPEHASH_SRC);
    auto nameh = keccak256(DOMAIN_NAME);
    auto verh = keccak256(DOMAIN_VERSION);
    std::memcpy(buf + 0, dth.data(), 32);
    std::memcpy(buf + 32, nameh.data(), 32);
    std::memcpy(buf + 64, verh.data(), 32);
    word_u64(chain_id, buf + 96);
    word_address(gate, buf + 128);
    return keccak256(buf, sizeof(buf));
}

hash32 attestation_digest(
        const hash32& type_id,
        const hash32& payload_hash,
        uint64_t duty_id,
        uint64_t timestamp,
        const hash32& nonce,
        uint64_t chain_id,
        const uint8_t gate[GATE_ADDR_LEN]) {
    // struct_hash = keccak256(ATTESTATION_TYPEHASH || typeId || payloadHash ||
    //                         word(dutyId) || word(timestamp) || nonce)
    uint8_t sh[192];
    auto ath = keccak256(ATTESTATION_TYPEHASH_SRC);
    std::memcpy(sh + 0, ath.data(), 32);
    std::memcpy(sh + 32, type_id.data(), 32);
    std::memcpy(sh + 64, payload_hash.data(), 32);
    word_u64(duty_id, sh + 96);
    word_u64(timestamp, sh + 128);
    std::memcpy(sh + 160, nonce.data(), 32);
    auto struct_hash = keccak256(sh, sizeof(sh));

    // digest = keccak256(0x1901 || domainSeparator || struct_hash)
    uint8_t buf[66];
    buf[0] = 0x19;
    buf[1] = 0x01;
    auto ds = exiom_domain_separator(chain_id, gate);
    std::memcpy(buf + 2, ds.data(), 32);
    std::memcpy(buf + 34, struct_hash.data(), 32);
    return keccak256(buf, sizeof(buf));
}

hash32 fallback_attestation_digest(
        const hash32& prev_tip,
        uint64_t height,
        uint64_t not_after,
        uint64_t duty_id,
        uint64_t timestamp,
        const hash32& nonce,
        uint64_t chain_id,
        const uint8_t gate[GATE_ADDR_LEN]) {
    return attestation_digest(
            fallback_type_id(),
            fallback_payload_hash(prev_tip, height, not_after),
            duty_id,
            timestamp,
            nonce,
            chain_id,
            gate);
}

}  // namespace oracle_fallback
