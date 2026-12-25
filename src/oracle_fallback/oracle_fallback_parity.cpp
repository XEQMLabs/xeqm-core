// Cross-implementation parity gate for the EXIOM Oracle fallback-duty EIP-712
// attestation digest. The daemon must reconstruct BYTE-FOR-BYTE the 32-byte message
// the committee signed, or a stall-recovery block verified by upgraded nodes diverges
// from the one the committee authorized — a chain split.
//
// Pinned to the canonical cross-language vectors in test-vectors/attestation-digest.json
// (generated from the platform TS, asserted by Solidity and by the sidecar's
// attestation_digest_matches_shared_vectors). The three generic cases below are copied
// from that file verbatim; regenerate with `npx tsx server/gen-attest-vectors.mts`.
//
// The fallback-specific anchors (type id, payload hash, full digest) are generated
// INDEPENDENTLY with foundry `cast keccak` over the same test gate/chainId, so this
// test does not merely check our own code against itself.
//
// Built only with -DBUILD_TESTS=ON. Also compiles standalone against keccak.c:
//   g++ -std=c++20 -I../.. oracle_fallback.cpp oracle_fallback_parity.cpp \
//       ../crypto/keccak.c -o ofp && ./ofp

#include "oracle_fallback.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

using oracle_fallback::hash32;

static int failures = 0;

static hash32 h(const std::string& hex) {
    hash32 out{};
    for (size_t i = 0; i < 32; i++)
        out[i] = static_cast<uint8_t>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
    return out;
}

static std::string to_hex(const hash32& b) {
    static const char* d = "0123456789abcdef";
    std::string s = "0x";
    for (uint8_t x : b) {
        s += d[x >> 4];
        s += d[x & 0xf];
    }
    return s;
}

static void expect_eq(const std::string& label, const hash32& got, const std::string& want) {
    if (to_hex(got) == want)
        printf("  ok   %s\n", label.c_str());
    else {
        printf("  FAIL %s\n       got  %s\n       want %s\n", label.c_str(), to_hex(got).c_str(),
               want.c_str());
        failures++;
    }
}

int main() {
    printf("oracle_fallback attestation-digest parity\n");

    // test-vectors/attestation-digest.json: chain_id 4663, gate 0x2222..2222.
    const uint64_t CHAIN_ID = 4663;
    uint8_t gate[20];
    std::memset(gate, 0x22, sizeof(gate));

    // 1. The EIP-712 typehash and domain separator (the roots of every digest).
    //    keccak256(ATTESTATION_TYPEHASH_SRC) is exercised inside attestation_digest; here
    //    we pin the domain separator the vectors publish for this gate+chain.
    expect_eq("domain_separator(4663, 0x2222..2222)", oracle_fallback::exiom_domain_separator(CHAIN_ID, gate),
              "0x9a1399e45007c98caebb52057116e1bb151488a72a1dad0e339115f214773bc2");

    // 2. The three generic shared cases (non-fallback duty types), verbatim from the file.
    struct Case {
        const char* name;
        const char* type_id;
        const char* payload_hash;
        uint64_t duty_id;
        uint64_t timestamp;
        const char* nonce;
        const char* digest;
    };
    const Case cases[] = {
            {"compliance.mask.v1",
             "0xdadaff89f6a1d8d1d73d6baa7ba306eab5afa46b6db421bd13d4eb031c6573cb",
             "0x0000000000000000000000000000000000000000000000000000000000000abc", 1, 1790000000,
             "0x0000000000000000000000000000000000000000000000000000000000000011",
             "0x23a26b5cd2481562b52cccb46d2b3a71b4690e576abda91c24e5629dba72edf5"},
            {"price.reference.v1",
             "0xca8574bc505081cf1fd4b17f759ead5b3bad83795b0223c5d24d98c3c91688ae",
             "0x0000000000000000000000000000000000000000000000000000000000000def", 7, 1790000123,
             "0x0000000000000000000000000000000000000000000000000000000000000022",
             "0x34ba99f876f10c5ce626797dd09c83155c55ba7a0739522a06b02bcf69ce3484"},
            {"random.beacon.v1",
             "0x09ef07035fc563f7d696e7636d1968725d652d35db1174808fde81888b0eee95",
             "0x0000000000000000000000000000000000000000000000000000000000000001", 99, 1790009999,
             "0x00000000000000000000000000000000000000000000000000000000000000ff",
             "0x7d57222980f50c9b266b5544079a564505c37ca88be96908cbac344b4e03fbed"},
    };
    for (const auto& c : cases) {
        auto got = oracle_fallback::attestation_digest(
                h(std::string(c.type_id).substr(2)), h(std::string(c.payload_hash).substr(2)),
                c.duty_id, c.timestamp, h(std::string(c.nonce).substr(2)), CHAIN_ID, gate);
        expect_eq(std::string("digest ") + c.name, got, c.digest);
    }

    // 3. Fallback-specific layer, pinned to independent `cast keccak` anchors.
    //    fallback_type_id == keccak256("xeqm.fallback.v1").
    expect_eq("fallback_type_id", oracle_fallback::fallback_type_id(),
              "0xc497f9bcba02e3465b447918baa8e00d8caa0eda16213e94345dae98db5941dd");

    //    payload prevTip=..aa, height=42, notAfter=1790000000.
    hash32 prev_tip{};
    prev_tip[31] = 0xaa;
    expect_eq("fallback_payload_hash(..aa,42,1790000000)",
              oracle_fallback::fallback_payload_hash(prev_tip, 42, 1790000000),
              "0x9fb887ed2b5eef6588b676cb76b7c6b9f93bcd55a39134eeb831542356bcfbda");

    //    full fallback digest: dutyId=5, timestamp=1790000050, nonce=..11, gate/chain as above.
    hash32 nonce{};
    nonce[31] = 0x11;
    expect_eq("fallback_attestation_digest",
              oracle_fallback::fallback_attestation_digest(prev_tip, 42, 1790000000, 5, 1790000050,
                                                           nonce, CHAIN_ID, gate),
              "0x700d75349abda64f19bb2b843672fe888b987dcf2180f248bd4fe62bafde5112");

    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("ALL PASS\n");
    return 0;
}
