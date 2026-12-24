// SPDX-License-Identifier: LicenseRef-Proprietary
// Copyright © 2026 Vellitas LLC
#include "bls12381.h"

#include <cstring>

namespace bls12381 {

// "EXIOM_ORACLE_DUTY_V1_BLS12381G1_XMD:SHA-256_SSWU_RO_" — must byte-match
// sidecar/src/bls.rs DST_DUTY. The length excludes the implicit NUL.
const uint8_t DST_DUTY[] = "EXIOM_ORACLE_DUTY_V1_BLS12381G1_XMD:SHA-256_SSWU_RO_";
const std::size_t DST_DUTY_LEN = sizeof(DST_DUTY) - 1;

namespace {

constexpr std::size_t FP_LEN = 48;  // bytes per field element (big-endian)
constexpr std::size_t PAD = 16;     // leading zero pad in an EIP-2537 field slot

// BLS12-381 base field modulus p, 48 bytes big-endian. EIP-2537 (and the gate's
// precompile) require every field element to be strictly less than p; arkworks
// on the sidecar side reduces mod p, so a canonical encoding is < p either way.
// We reject >= p to match the on-chain gate, the ultimate arbiter.
constexpr uint8_t P[FP_LEN] = {
    0x1a, 0x01, 0x11, 0xea, 0x39, 0x7f, 0xe6, 0x9a, 0x4b, 0x1b, 0xa7, 0xb6,
    0x43, 0x3b, 0xac, 0xd7, 0x64, 0x77, 0x4b, 0x84, 0xf3, 0x85, 0x12, 0xbf,
    0x67, 0x30, 0xd2, 0xa0, 0xf6, 0xb0, 0xf6, 0x24, 0x1e, 0xab, 0xff, 0xfe,
    0xb1, 0x53, 0xff, 0xff, 0xb9, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xaa, 0xab};

bool is_all_zero(const uint8_t* b, std::size_t n) {
  for (std::size_t i = 0; i < n; ++i)
    if (b[i] != 0) return false;
  return true;
}

// Decode one 64-byte EIP-2537 field slot (16 zero pad + 48 BE) into a blst_fp.
// Rejects a dirty pad and a value >= p.
bool decode_fp(const uint8_t slot[64], blst_fp* out) {
  if (!is_all_zero(slot, PAD)) return false;              // dirty pad
  if (std::memcmp(slot + PAD, P, FP_LEN) >= 0) return false;  // >= modulus
  blst_fp_from_bendian(out, slot + PAD);
  return true;
}

// Encode a blst_fp into a 64-byte EIP-2537 field slot.
void encode_fp(const blst_fp* v, uint8_t slot[64]) {
  std::memset(slot, 0, PAD);
  blst_bendian_from_fp(slot + PAD, v);
}

}  // namespace

bool g1_from_eip2537(const uint8_t in[G1_LEN], blst_p1_affine* out) {
  if (is_all_zero(in, G1_LEN)) {           // point at infinity
    std::memset(out, 0, sizeof(*out));
    return true;
  }
  if (!decode_fp(in, &out->x)) return false;
  if (!decode_fp(in + 64, &out->y)) return false;
  // On-curve alone admits small-subgroup points, where signatures forge; the
  // subgroup check is what makes the point usable. Both matter.
  if (!blst_p1_affine_on_curve(out)) return false;
  if (!blst_p1_affine_in_g1(out)) return false;
  return true;
}

bool g2_from_eip2537(const uint8_t in[G2_LEN], blst_p2_affine* out) {
  if (is_all_zero(in, G2_LEN)) {           // point at infinity
    std::memset(out, 0, sizeof(*out));
    return true;
  }
  // (x.c0, x.c1, y.c0, y.c1) for an element c0 + c1*u; blst stores c0 in fp[0].
  if (!decode_fp(in, &out->x.fp[0])) return false;
  if (!decode_fp(in + 64, &out->x.fp[1])) return false;
  if (!decode_fp(in + 128, &out->y.fp[0])) return false;
  if (!decode_fp(in + 192, &out->y.fp[1])) return false;
  if (!blst_p2_affine_on_curve(out)) return false;
  if (!blst_p2_affine_in_g2(out)) return false;
  return true;
}

void eip2537_from_g1(const blst_p1_affine* p, uint8_t out[G1_LEN]) {
  if (blst_p1_affine_is_inf(p)) {
    std::memset(out, 0, G1_LEN);
    return;
  }
  encode_fp(&p->x, out);
  encode_fp(&p->y, out + 64);
}

void eip2537_from_g2(const blst_p2_affine* p, uint8_t out[G2_LEN]) {
  if (blst_p2_affine_is_inf(p)) {
    std::memset(out, 0, G2_LEN);
    return;
  }
  encode_fp(&p->x.fp[0], out);
  encode_fp(&p->x.fp[1], out + 64);
  encode_fp(&p->y.fp[0], out + 128);
  encode_fp(&p->y.fp[1], out + 192);
}

void hash_to_g1(const uint8_t* msg, std::size_t msg_len,
                const uint8_t* dst, std::size_t dst_len,
                blst_p1_affine* out) {
  blst_p1 h;
  blst_hash_to_g1(&h, msg, msg_len, dst, dst_len, nullptr, 0);
  blst_p1_to_affine(out, &h);
}

bool committee_verify(const uint8_t agg_sig[G1_LEN],
                      const uint8_t* msg, std::size_t msg_len,
                      const std::vector<std::array<uint8_t, G2_LEN>>& keys,
                      const uint8_t* dst, std::size_t dst_len) {
  if (keys.empty()) return false;

  blst_p1_affine sig;
  if (!g1_from_eip2537(agg_sig, &sig)) return false;

  blst_p2_affine k;
  if (!g2_from_eip2537(keys[0].data(), &k)) return false;
  blst_p2 acc;
  blst_p2_from_affine(&acc, &k);
  for (std::size_t i = 1; i < keys.size(); ++i) {
    if (!g2_from_eip2537(keys[i].data(), &k)) return false;
    blst_p2_add_or_double_affine(&acc, &acc, &k);
  }

  blst_p2_affine apk;
  blst_p2_to_affine(&apk, &acc);
  if (blst_p2_affine_is_inf(&apk)) return false;  // a cancelled key set

  // hash_or_encode = 1 -> hash_to_curve (RO), matching the _RO_ DST. This is
  // e(sig, g2_generator) == e(H(msg), apk) expressed as a product == identity.
  BLST_ERROR e = blst_core_verify_pk_in_g2(&apk, &sig, /*hash_or_encode=*/1,
                                           msg, msg_len, dst, dst_len,
                                           nullptr, 0);
  return e == BLST_SUCCESS;
}

}  // namespace bls12381
