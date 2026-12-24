// SPDX-License-Identifier: LicenseRef-Proprietary
// Copyright © 2026 Vellitas LLC
//
// BLS12-381 aggregate-signature verification for committee Pulse-fallback blocks.
//
// This is the daemon's VERIFY-ONLY counterpart to the sidecar's signer
// (sidecar/src/bls.rs). It never holds a secret and never signs; it only checks
// an aggregate the oracle committee produced. Every value here is pinned to the
// same cross-language vectors the sidecar and the on-chain EIP-2537 gate use —
// three independent implementations of one scheme is exactly where encodings
// drift, and a drift reads as "every fallback block is rejected" with nothing to
// point at.
//
// Scheme: minimal-signature-size. Public keys in G2, signatures in G1, message
// hashed to G1 (RFC 9380 XMD:SHA-256 SSWU_RO). This matches sidecar/src/bls.rs
// byte for byte; do not change anything here without changing it there and the
// vectors together.
//
// NOTE: this is BLS12-381, a DIFFERENT curve from src/bls (BN256/alt-bn128, the
// ETH-rewards path). They are not interchangeable.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "blst.h"

namespace bls12381 {

// EIP-2537 uncompressed encoding lengths.
inline constexpr std::size_t G1_LEN = 128;  // x||y
inline constexpr std::size_t G2_LEN = 256;  // x.c0||x.c1||y.c0||y.c1

// The duty ciphersuite domain-separation tag, byte-identical to the sidecar's
// DST_DUTY (bls.rs). Defined in the .cpp; use the companion length.
extern const uint8_t DST_DUTY[];
extern const std::size_t DST_DUTY_LEN;

// Decode EIP-2537 bytes to a validated affine point. Returns false on any
// malformed or invalid input: wrong length is handled by the typed array, and a
// dirty 16-byte pad, a field element >= p, a point off the curve, or a point
// outside the prime-order subgroup are all rejected. The point at infinity
// (all-zero) decodes successfully, mirroring the sidecar.
bool g1_from_eip2537(const uint8_t in[G1_LEN], blst_p1_affine* out);
bool g2_from_eip2537(const uint8_t in[G2_LEN], blst_p2_affine* out);

// Encode an affine point to EIP-2537 bytes (the inverse). Infinity -> all-zero.
void eip2537_from_g1(const blst_p1_affine* p, uint8_t out[G1_LEN]);
void eip2537_from_g2(const blst_p2_affine* p, uint8_t out[G2_LEN]);

// Hash a message to G1 (RFC 9380 hash_to_curve, XMD:SHA-256, SSWU, RO variant)
// under the given DST. out is the affine image.
void hash_to_g1(const uint8_t* msg, std::size_t msg_len,
                const uint8_t* dst, std::size_t dst_len,
                blst_p1_affine* out);

// Aggregate verify over a committee: returns true iff
//   e(aggSig, g2_generator) == e(H(msg), sum(keys))
// holds for EXACTLY the given key set (sound only because every signer signs the
// same message). keys are EIP-2537 G2 encodings, each validated on decode; the
// summed key is rejected if it is the point at infinity (a cancelled set).
// Any decode failure, or a summed key of infinity, yields false.
bool committee_verify(const uint8_t agg_sig[G1_LEN],
                      const uint8_t* msg, std::size_t msg_len,
                      const std::vector<std::array<uint8_t, G2_LEN>>& keys,
                      const uint8_t* dst, std::size_t dst_len);

}  // namespace bls12381
