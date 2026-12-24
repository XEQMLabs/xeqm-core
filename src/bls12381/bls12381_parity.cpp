// SPDX-License-Identifier: LicenseRef-Proprietary
// Copyright © 2026 Vellitas LLC
//
// Cross-implementation parity gate for the committee BLS12-381 verifier. This is
// the test that must pass before anything else in slice 4: the daemon must
// accept exactly the aggregate a sidecar produces, and reject near-misses.
//
// The three vectors below are copied verbatim from sidecar/src/bls.rs (keys
// 0x11/0x22/0x33 over MSG). This test regenerates them from the secret keys
// using blst and asserts byte equality, then exercises committee_verify. If any
// encoding or the hash-to-curve drifts, a vector mismatches here loudly.
//
// Standalone: links only blst + bls12381.cpp, so it validates the crypto without
// an hour-long full-daemon relink.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "bls12381.h"
#include "blst.h"

namespace {

using bls12381::DST_DUTY;
using bls12381::DST_DUTY_LEN;
using bls12381::G1_LEN;
using bls12381::G2_LEN;

const uint8_t DST_POP[] = "EXIOM_ORACLE_POP_V1_BLS12381G1_XMD:SHA-256_SSWU_RO_";
const std::size_t DST_POP_LEN = sizeof(DST_POP) - 1;

const char* MSG_STR = "exiom duty digest vector v1";

// Vectors from sidecar/src/bls.rs (the TypeScript suite's too).
const char* HASH_TO_G1 =
    "0x0000000000000000000000000000000014bb583be02e8fc23a9c48f5fb7c876313a4eabd63a48d33e6b020fec794fcb1f748155bff575e49d4ad57f04ae2d0cd"
    "000000000000000000000000000000000a5f3669353b501a44003d11d909fbbc2e9bb9b149e1c01b775a4e2db4b21df71a16379e726971d2e5d69a7c22770f0f";
const char* PK0 =
    "0x00000000000000000000000000000000125c0b088433c8fcee5f722f56f40d76873e4f25a1e69ae001b3ae6418e47a7bbb47228cb64fe55ced244976b98d32fb"
    "00000000000000000000000000000000055ee687dbc4afab98c79deea7583de9742d19d36d33fcfba05f39adee8de27b6f52c2e4ce2a9c60f20bd480bb73a5600"
    "00000000000000000000000000000000a9d174771647318413b67ef27821e76ea89a0ac12de2651bd79bb44360c8bc65585485e9cf0fd83d34dbaa56adc891a0"
    "000000000000000000000000000000017aceefef83c27440b4784134d338c72f391cde93809f6101faf1baf29404d7a175b0d5c4e09c95a071f0ba07a15a0c5";
const char* AGG_SIG =
    "0x0000000000000000000000000000000012d5cda7c2ea6acab4e5d58bd0fa91bd6996cfc4c1bb17dc52976730637c5146d064e3a64b56b608ba76caf5507de0f9"
    "00000000000000000000000000000000170531c7f983b4bea4962f6684172a846cd7126ac9f3f092d63717da7b3eea846ca6a6245fedbc099f6d376080058f4b";

int g_fail = 0;

void expect(bool cond, const char* what) {
  std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", what);
  if (!cond) ++g_fail;
}

std::string to_hex(const uint8_t* b, std::size_t n) {
  static const char* H = "0123456789abcdef";
  std::string s = "0x";
  for (std::size_t i = 0; i < n; ++i) {
    s.push_back(H[b[i] >> 4]);
    s.push_back(H[b[i] & 0xf]);
  }
  return s;
}

// pk = [sk] * G2_generator, as an EIP-2537 G2 encoding.
std::array<uint8_t, G2_LEN> pubkey_enc(uint8_t sk_byte) {
  uint8_t sk[32];
  std::memset(sk, sk_byte, 32);
  blst_scalar s;
  blst_scalar_from_bendian(&s, sk);
  blst_p2 pk;
  blst_p2_mult(&pk, blst_p2_generator(), s.b, 255);  // generator is projective
  blst_p2_affine pk_aff;
  blst_p2_to_affine(&pk_aff, &pk);
  std::array<uint8_t, G2_LEN> out{};
  bls12381::eip2537_from_g2(&pk_aff, out.data());
  return out;
}

// sig = [sk] * H(msg), affine.
void sign(uint8_t sk_byte, const uint8_t* msg, std::size_t mlen, blst_p1_affine* out) {
  blst_p1_affine h_aff;
  bls12381::hash_to_g1(msg, mlen, DST_DUTY, DST_DUTY_LEN, &h_aff);
  blst_p1 h;
  blst_p1_from_affine(&h, &h_aff);
  uint8_t sk[32];
  std::memset(sk, sk_byte, 32);
  blst_scalar s;
  blst_scalar_from_bendian(&s, sk);
  blst_p1 sig;
  blst_p1_mult(&sig, &h, s.b, 255);
  blst_p1_to_affine(out, &sig);
}

}  // namespace

int main() {
  const uint8_t* msg = reinterpret_cast<const uint8_t*>(MSG_STR);
  const std::size_t mlen = std::strlen(MSG_STR);

  std::printf("bls12381 cross-impl parity gate\n");

  // 1. hash-to-curve matches the sidecar (the single most load-bearing check).
  {
    blst_p1_affine h;
    bls12381::hash_to_g1(msg, mlen, DST_DUTY, DST_DUTY_LEN, &h);
    uint8_t enc[G1_LEN];
    bls12381::eip2537_from_g1(&h, enc);
    expect(to_hex(enc, G1_LEN) == HASH_TO_G1, "hash_to_g1(MSG,DST) == HASH_TO_G1");
  }

  // 2. public key encoding (scalar mult + G2 component order) matches.
  {
    auto pk0 = pubkey_enc(0x11);
    expect(to_hex(pk0.data(), G2_LEN) == PK0, "pubkey(0x11) == PK0");
  }

  // 3. aggregate signature matches.
  blst_p1_affine s11, s22, s33;
  sign(0x11, msg, mlen, &s11);
  sign(0x22, msg, mlen, &s22);
  sign(0x33, msg, mlen, &s33);
  std::array<uint8_t, G1_LEN> agg_enc{};
  {
    blst_p1 acc;
    blst_p1_from_affine(&acc, &s11);
    blst_p1_add_or_double_affine(&acc, &acc, &s22);
    blst_p1_add_or_double_affine(&acc, &acc, &s33);
    blst_p1_affine agg;
    blst_p1_to_affine(&agg, &acc);
    bls12381::eip2537_from_g1(&agg, agg_enc.data());
    expect(to_hex(agg_enc.data(), G1_LEN) == AGG_SIG, "aggregate(0x11,0x22,0x33) == AGG_SIG");
  }

  // 4. committee_verify accepts the aggregate against exactly its signers.
  std::vector<std::array<uint8_t, G2_LEN>> keys = {pubkey_enc(0x11), pubkey_enc(0x22), pubkey_enc(0x33)};
  expect(bls12381::committee_verify(agg_enc.data(), msg, mlen, keys, DST_DUTY, DST_DUTY_LEN),
         "committee_verify accepts the three signers");

  // 5. rejects a dropped signer (two of the three keys).
  {
    std::vector<std::array<uint8_t, G2_LEN>> two = {keys[0], keys[1]};
    expect(!bls12381::committee_verify(agg_enc.data(), msg, mlen, two, DST_DUTY, DST_DUTY_LEN),
           "rejects a dropped signer");
  }

  // 6. rejects an extra claimed signer (a key that did not sign).
  {
    std::vector<std::array<uint8_t, G2_LEN>> four = keys;
    four.push_back(pubkey_enc(0x44));
    expect(!bls12381::committee_verify(agg_enc.data(), msg, mlen, four, DST_DUTY, DST_DUTY_LEN),
           "rejects an extra claimed signer");
  }

  // 7. rejects the wrong DST (a proof-of-possession tag cannot verify a duty).
  expect(!bls12381::committee_verify(agg_enc.data(), msg, mlen, keys, DST_POP, DST_POP_LEN),
         "rejects the wrong DST");

  // 8. rejects a flipped bit in the aggregate signature (decode or verify fail).
  {
    auto bad = agg_enc;
    bad[G1_LEN - 1] ^= 0x01;
    expect(!bls12381::committee_verify(bad.data(), msg, mlen, keys, DST_DUTY, DST_DUTY_LEN),
           "rejects a flipped bit in the aggregate");
  }

  // 9. decode round-trips a valid G2 key.
  {
    auto pk0 = pubkey_enc(0x11);
    blst_p2_affine p;
    bool ok = bls12381::g2_from_eip2537(pk0.data(), &p);
    uint8_t re[G2_LEN];
    bls12381::eip2537_from_g2(&p, re);
    expect(ok && std::memcmp(re, pk0.data(), G2_LEN) == 0, "g2 decode/encode round-trips");
  }

  // 10. rejects an off-curve / dirty encoding.
  {
    auto bad = agg_enc;
    bad[0] = 0x01;  // dirty pad -> decode fails
    blst_p1_affine p;
    expect(!bls12381::g1_from_eip2537(bad.data(), &p), "rejects a dirty-pad G1 encoding");
    auto off = agg_enc;
    off[G1_LEN - 1] ^= 0x01;  // perturb y -> off curve or wrong subgroup
    expect(!bls12381::g1_from_eip2537(off.data(), &p), "rejects an off-curve G1 encoding");
  }

  std::printf("%s (%d failure%s)\n", g_fail == 0 ? "ALL PASS" : "FAILED",
              g_fail, g_fail == 1 ? "" : "s");
  return g_fail == 0 ? 0 : 1;
}
