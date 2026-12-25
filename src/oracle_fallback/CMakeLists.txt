# EXIOM Oracle fallback-duty EIP-712 attestation digest (slice 4 / HF23).
# Reconstructs, in the daemon, the exact 32-byte message the oracle committee signed
# for a Pulse stall-recovery block, so src/bls12381 (committee_verify) can check the
# aggregate. keccak-only; pinned byte-for-byte to the sidecar and the on-chain gate
# via the cross-impl parity test. Does NOT reuse src/bls (BN256 ETH-rewards curve).
oxen_add_library(oracle_fallback
    oracle_fallback.cpp)
target_link_libraries(oracle_fallback
    PUBLIC
    cncrypto)

# Cross-implementation parity gate (built only with -DBUILD_TESTS=ON). The daemon
# must rebuild exactly the digest the committee signed (test-vectors/attestation-digest.json).
if(BUILD_TESTS)
  add_executable(oracle-fallback-parity oracle_fallback_parity.cpp)
  target_link_libraries(oracle-fallback-parity oracle_fallback)
  add_test(NAME oracle-fallback-parity COMMAND oracle-fallback-parity)
endif()
