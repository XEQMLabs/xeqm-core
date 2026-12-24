# BLS12-381 aggregate-signature verification for committee Pulse-fallback blocks.
# Verify-only; pinned byte-for-byte to the sidecar (sidecar/src/bls.rs) and the
# on-chain EIP-2537 gate via the cross-impl parity test. Distinct from src/bls
# (BN256/alt-bn128, the ETH-rewards path) — a different curve, not reused.
oxen_add_library(bls12381
    bls12381.cpp)
target_link_libraries(bls12381
    PUBLIC
    blst)

# Cross-implementation parity gate (built only with -DBUILD_TESTS=ON). The
# daemon must accept exactly the sidecar's aggregate and reject near-misses.
if(BUILD_TESTS)
  add_executable(bls12381-parity bls12381_parity.cpp)
  target_link_libraries(bls12381-parity bls12381)
  add_test(NAME bls12381-parity COMMAND bls12381-parity)
endif()
