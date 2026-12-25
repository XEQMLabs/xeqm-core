#pragma once

// EXIOM Oracle fallback-duty EIP-712 attestation digest, reconstructed in the
// daemon.
//
// (slice 4 / HF23) A Pulse stall-recovery block carries a committee aggregate
// signature over the EIP-712 Attestation the oracle committee signed. To check
// that aggregate with src/bls12381 (committee_verify), the daemon must rebuild the
// exact 32-byte message the committee signed. That message is the EIP-712
// Attestation digest bound to the on-chain AttestationGate (verifyingContract) and
// its chain id.
//
// Every function here is pinned BYTE-FOR-BYTE to the oracle sidecar
// (sidecar/src/crypto.rs: keccak256, word_u64, word_address, exiom_domain_separator,
// attestation_digest, fallback_type_id, encode_fallback_payload) and to the on-chain
// gate (AttestationGateV5.sol: DOMAIN_TYPEHASH, ATTESTATION_TYPEHASH, _attestationDigest).
// A divergence here is a chain split, so the parity test checks these against the
// canonical cross-language vectors in test-vectors/attestation-digest.json.
//
// Uses only keccak (src/crypto/keccak) — no BLS and no cryptonote types — so it is a
// small, standalone-verifiable unit. The consensus layer converts crypto::hash <->
// hash32 (identical 32-byte layout) when wiring this to a tx_extra_committee_fallback.

#include <array>
#include <cstddef>
#include <cstdint>

namespace oracle_fallback {

using hash32 = std::array<uint8_t, 32>;

inline constexpr std::size_t GATE_ADDR_LEN = 20;  // an EVM address, raw bytes

// keccak256("xeqm.fallback.v1") — the fallback duty typeId (== gate typeId ==
// sidecar fallback_type_id()).
hash32 fallback_type_id();

// abi.encode(bytes32 prevTip, uint256 height, uint256 notAfter) -> exactly 96 bytes:
// prevTip, then height and notAfter each as a big-endian uint256 word.
std::array<uint8_t, 96> encode_fallback_payload(
        const hash32& prev_tip, uint64_t height, uint64_t not_after);

// keccak256 of the 96-byte fallback payload — the Attestation payloadHash.
hash32 fallback_payload_hash(const hash32& prev_tip, uint64_t height, uint64_t not_after);

// EIP-712 domain separator for the "EXIOM Oracle" (version "1") gate at `gate` on
// `chain_id`: keccak256(abi.encode(DOMAIN_TYPEHASH, keccak256(name), keccak256("1"),
// chainId, verifyingContract)).
hash32 exiom_domain_separator(uint64_t chain_id, const uint8_t gate[GATE_ADDR_LEN]);

// The 32-byte EIP-712 Attestation digest the committee signs:
// keccak256(0x19 0x01 || domainSeparator || keccak256(abi.encode(ATTESTATION_TYPEHASH,
//           typeId, payloadHash, dutyId, timestamp, nonce))).
// Generic over typeId/payloadHash so it also covers the non-fallback duty types the
// shared vectors pin.
hash32 attestation_digest(
        const hash32& type_id,
        const hash32& payload_hash,
        uint64_t duty_id,
        uint64_t timestamp,
        const hash32& nonce,
        uint64_t chain_id,
        const uint8_t gate[GATE_ADDR_LEN]);

// Convenience: the fallback-duty digest from its raw bindings, i.e.
// attestation_digest(fallback_type_id(), fallback_payload_hash(prevTip,height,notAfter), ...).
hash32 fallback_attestation_digest(
        const hash32& prev_tip,
        uint64_t height,
        uint64_t not_after,
        uint64_t duty_id,
        uint64_t timestamp,
        const hash32& nonce,
        uint64_t chain_id,
        const uint8_t gate[GATE_ADDR_LEN]);

}  // namespace oracle_fallback
