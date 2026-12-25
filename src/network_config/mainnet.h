#pragma once

#include "../cryptonote_config.h"
#include "network_config.h"

using namespace std::literals;
namespace cryptonote::config::mainnet {

inline constexpr std::array seeds = {
        "147.93.0.247:9230"sv, // seed-1.xeqmlabs.com
        "194.238.25.200:9230"sv, // seed-2.xeqmlabs.com
        "62.146.169.98:9230"sv, // seed-3.xeqmlabs.com
        "158.220.116.207:9230"sv, // seed-4.xeqmlabs.com
        "217.216.108.148:9230"sv, // seed-5.xeqmlabs.com
};

// HF22 authorized fallback signers: one dedicated key per host, secret loaded on that host via
// --fallback-signer-key-file, staggered with --fallback-signer-delay-rounds 0 / 2 / 4.
inline constexpr std::array fallback_miner_pubkeys = {
        "69c287255899a3633906b4c3e358f42748c0894987672a28730e9bb7b31b27c9"sv,  // delay 0
        "bdffb531a652ce95e7ba62c4589d7f7138cbbfe10927cc1f2708c7ea4603aab1"sv,  // delay 2
        "e1a49dc9488e43e4099028e8c7209b062cbdf1f48ff6467ad4dd6ba71c6ab46b"sv,  // delay 4
};

// (slice 4 / HF23) EXIOM Oracle committee BLS public keys: the seated members of
// the on-chain AttestationGate V5 (0x2e1A26a55cB53AB4bA6d097f9f69de61E1efFA84,
// mainnet chain 4663), pinned here as a consensus constant. Each is an EIP-2537
// uncompressed G2 point (256 bytes) as hex, byte-identical to the gate's
// bls_pubkey and to what the sidecar signs under, so the daemon, the sidecar and
// the gate all agree. The daemon decodes these and verifies a committee
// aggregate with src/bls12381 (committee_verify); the threshold is
// COMMITTEE_K = ceil(2N/3) = 6 of 9.
//
// Reproducible extraction (run at each release cut; the result MUST equal the
// gate, or the daemon would reject the committee's own aggregates). Pipe the
// gate member list through jq, in gate_member_index order:
//   curl -s https://api.exiom.network/v1/oracle/gate/members
//   | jq -r '.members | map(select(.gate_member_index != null))
//            | sort_by(.gate_member_index)[]
//            | "\"" + (.bls_pubkey[2:]) + "\"sv,  // idx "
//              + (.gate_member_index|tostring) + "  " + .oracle_address'
// Order is by gate_member_index (0..N-1); the enrolled-but-unseated members
// (gate_member_index null) are NOT part of the committee.
inline constexpr std::array committee_bls_pubkeys = {
        "0000000000000000000000000000000003460a22f5e6b15aa5a12abd2645f4feec4832d4d8ef497ac03377ab9df205ece11f2018b369945e2e1967f769defe1a0000000000000000000000000000000013b18820d2b4ada36ad57b213780087efb68f53b35d4a78b262d55cfd10f69162e478544ad0225e1d58d79692e86183d000000000000000000000000000000000bd7fcf7773fc14793b27f67f26a9f1646aa42f5ec67ae26b554ff89068b49c60e67bff1be89b3d5b440100d7568b06300000000000000000000000000000000119e415346cf8fc14a80d77afb6b953371fd131f3e5b30a56e5b1c069ff5a62d4d2ae38c092beedd229e7d96f269c64e"sv,  // idx 0  0x11adc01efdcee3eacf5fba56a7335c29db9670c2
        "0000000000000000000000000000000013f7ef83a27542f8cefd03012a7391ec075634f5a4b52f54219d9bc1b26ff6c8557a8d935d2ae666f5b8ecba0a6ae54e000000000000000000000000000000000f983aa0114024168e0a43e592c218b523c7521200b081ece8220e56a81f79b273cd6cd14adbcbfc179e63e14efd1d83000000000000000000000000000000001726122a5501c966b1d27bf8f5ad5dbdce7d0f66737e07addd57b6d4009ecc894e9abafe23a2a204136f8ac1ba43366c0000000000000000000000000000000016a8b4754da32771684f8c28b14b1351d39586648763e11d0481dbefe6b67d7291f989a2d4b9332005399cbd14c88448"sv,  // idx 1  0x3236fedf5ca22fd2bfbb958bfb592a9a5a928557
        "000000000000000000000000000000000758dc34e12263e35d4f6778be5137add62e9481d27cd9b52c5c3f46e0165d49c50f34f5069ceab086d4a178f42fe85d000000000000000000000000000000000c180215a996fe77a96c41d50d013c4330b7ee049bca886648fdf5f43637e666f5a30a18983316a36670a1c026de918a0000000000000000000000000000000007b5c3c7cd783ab8a3ff663b1f45663eb8d7359febb61ce83333e8751759688006cd07e3aef9f15820f52d9fc16f72860000000000000000000000000000000010d5910bf2a251f0635da8e38a8c840072e905bff2363f20fb473d971414b48052d62140675216a452978eb06427d525"sv,  // idx 2  0x389bdf0ef4af594a49aa5a92350e06a1169bac99
        "0000000000000000000000000000000019db395418ed56b5c2da67c97d1553e65fb77e515bdf11a15eefc40dca70d37df0612300bf7a4349161292347c35edc4000000000000000000000000000000001575e1aa4b066be3b00972501653a0bcf8d75af513b0ca63bbe3a578b9fe71fdf861c9acd5b2e2005de79a26cefc8e6d00000000000000000000000000000000078f86561418fb7296882a2bbbc773f57963b4d0abd29ba35cc17a3504fef67ab079861f02cf298e6b1d0a88728ed2bf000000000000000000000000000000000fb87cb895cc3b4391ce2212d315de194898459e629afc8998cd3f6c0e1b56b021f566050290c1df153d86c62a47782f"sv,  // idx 3  0x3e69572e1cbbdbe0feb7d6c21a04ab250f232fdc
        "0000000000000000000000000000000015185461e1dfb7f5166bd150e79c25204583ac4dbf906ee49044d6215916fe6bb7cf2c78865dd05662962d15c425afee00000000000000000000000000000000056d4536220774dee8b420cced505d92374129429395492c0cb1f8009c5434bc28db36731ecf07d8f9718be01b8098260000000000000000000000000000000007173958017e60c0f0eda4f46abffd98381758d784530bd5d1f53940b733dfa4e93f48342a3d3b5ab986408b185618f3000000000000000000000000000000000cc6eb80f46995545b835bec3984b81d714f1e04f2202a9a88d690300c003a0871c05e7bacfc36b9015b8971dc9f84b8"sv,  // idx 4  0x448f82b0c035e10cb3d5302afd09a05693525b09
        "000000000000000000000000000000000a902db7e2cf2dd1ed9de7fae949c748ded8cf12b86ce9914ce4a5d7d1c95315846aa996fc4a40eb7a51e0feeb40ef3a00000000000000000000000000000000100241b639263cec1c423d39fffa574cd916830fcd30cf7d9397dadb9fe45896733aefb69ededb58ac6c78b09809bf2e00000000000000000000000000000000171679f751986ac0de44353795cae5fc2a9921f31395d846bf520ffea76dd14f23000babc4c290c762981ecfea392e6c0000000000000000000000000000000002b0655e561a89ecedea653e6ed1097244ab247dc53d02fd74e5f7841ac6cda218cd1aa27a47f66cca8176968bd304e4"sv,  // idx 5  0x682186e689e539c6195755219e5088b7d033e3a1
        "00000000000000000000000000000000162266ada4da987f3952de1c7e95925c441e220cecd580ddb521eb7561361595df68a16afa3149d003616a3a9db88b51000000000000000000000000000000000464e376f2dd8c28129a1de8ae46e18a8072c82c7b7962960caddb07dd453fa4b684dafd870f2f2bad0644a188b2f1e90000000000000000000000000000000014abaa6cb5bf958096a7ec90cbe302eed2022fe3463847787c7b51bf01addbf6c06d0623fb018d6a011c631223fb19f300000000000000000000000000000000160c821bcc36fd3f8ec7bb1d10b955062f0cd1b854a3f6dae5025c3eacda839e4c197a21df3309e5b17d0809333c4ab9"sv,  // idx 6  0x79663e0a2e78be11f3f540d36e79c714cc55dc6a
        "000000000000000000000000000000000eed067fbacd8dd036751f898cb35a1115cc4cf5f7636493ea076c2a8b48337d799659dd889cceac9f4aeed6a3e1c0ef0000000000000000000000000000000007721b7590ee10cbb572e6610f4708698d2ef7f204a2af900047edc4ce5eadbeb08135ae7ed3cf2d6f1a66d962a0fdea0000000000000000000000000000000006c34a7a0575ba20a294357cbfc0709ab037fd0f44e0cf4818eaf9eee0bfe5082241cbc01c1fdb429cff639d2b237d0900000000000000000000000000000000033a424b1c83b2c4662d25a5e2f1fd6515bb4860aadbb285976eded517c64c27cf2b03c24e31486a63ed472417d1091c"sv,  // idx 7  0x7f68ca36bc01a6f89b24c967a8b447b4879e9b85
        "0000000000000000000000000000000002e988f29ded681e6240f7a7670684fc60690b02de166cc9907eb912142c9ac8236118a8c6dc0a0d38ceca9ce52aab150000000000000000000000000000000006dac3e7ebd99a71ea38729230166a2c4d6deb2807f946cd0c277d3acd3c82841da4ca5df2042645f3b288dc7cb02d37000000000000000000000000000000000a11ec6fd61a366b9ac8f25651059af8fdf9bd951a51d7c35c31bfc286b2084da20d5afed7c2b303f7b471724f1d9a450000000000000000000000000000000013165f45ad9c2458ceba8c4ac2698ff96638f94530743efb18d70ff269a387aef6854296518f128882f8b7005f0df9a9"sv,  // idx 8  0x9aae474f44001f1487fbff6f66e5a36166aec40a
};

static_assert(committee_bls_pubkeys.size() == 9,
        "mainnet committee must be the 9 seated AttestationGate members");
static_assert((2 * committee_bls_pubkeys.size() + 2) / 3 == 6,
        "mainnet committee threshold must be ceil(2N/3) = 6 of 9");
static_assert(
        [] {
            for (auto k : committee_bls_pubkeys)
                if (k.size() != 512)
                    return false;
            return true;
        }(),
        "each committee key must be an EIP-2537 uncompressed G2 point: 256 bytes = 512 hex chars");

// (slice 4 / HF23) The AttestationGate V5 (EXIOM Oracle) address on RH mainnet
// (chain 4663), as the EIP-712 verifyingContract: 20 bytes, lowercase hex, no 0x.
// This is the live, immutable gate the committee above signs under; the daemon
// binds every fallback attestation digest to it exactly as the sidecar does
// (sidecar/src/crypto.rs exiom_domain_separator). Reproduce: strip the 0x from the
// gate address in deployments/rh-mainnet.json and lowercase it.
inline constexpr std::string_view committee_gate_address =
        "2e1a26a55cb53ab4ba6d097f9f69de61e1effa84"sv;
static_assert(
        committee_gate_address.size() == 40,
        "gate address must be a 20-byte EVM address = 40 hex chars");

inline constexpr auto TARGET_BLOCK_TIME = 1min;
inline constexpr network_config config{
        .NETWORK_TYPE = network_type::MAINNET,
        .DEFAULT_CONFIG_SUBDIR = ""sv,
        .HEIGHT_ESTIMATE_HEIGHT = 32322,
        .HEIGHT_ESTIMATE_TIMESTAMP = 1710140000,
        .PUBLIC_ADDRESS_BASE58_PREFIX = 0x191eb4,
        .PUBLIC_INTEGRATED_ADDRESS_BASE58_PREFIX = 0x191eb3,
        .PUBLIC_SUBADDRESS_BASE58_PREFIX = 0x191eb2,
        .P2P_DEFAULT_PORT = 9230,
        .RPC_DEFAULT_PORT = 9231,
        .QNET_DEFAULT_PORT = 9232,
        .NETWORK_ID = {{
                0x45,
                0x51,
                0x55,
                0x49,  // "EQUI"
                0x4c,
                0x49,
                0x42,
                0x52,  // "LIBR"
                0x49,
                0x41,
                0x4e,
                0x54,  // "IANT"
                0x00,
                0x00,
                0x00,
                0x00,
        }},
        .P2P_SEED_NODES = seeds,
        .GENESIS_TX =
                "021e01ff0001e0929292c9fcd5eb0302e9fd9ecc323d8e5c7ef6a2f654f0a2fcad6066e25e08f90b228fbd9a51a2032c42011613fd188ec2108351fc47576e5a886eee82a1c962a175e81a9e5249ecc09ee572000000000000000000000000000000000000000000000000000000000000000000"sv
        ,
        .GENESIS_NONCE = 12345,
        .GOVERNANCE_REWARD_INTERVAL = 24h,
        .GOVERNANCE_WALLET_ADDRESS =
                {
                        "XEQM9BXYDV2A6wudXpKNLd9zQbC7HCGaYiKWC1ew6xyFhL81ds3E5TiMAqUsTg5VXqKvKvGbDHcbKERfxKgND6Xw5fDLZzgswz"
                },
        .UPTIME_PROOF_TOLERANCE = 5min,
        .UPTIME_PROOF_STARTUP_DELAY = 30s,
        .UPTIME_PROOF_CHECK_INTERVAL = 30s,
        .UPTIME_PROOF_FREQUENCY = 10min,
        .UPTIME_PROOF_VALIDITY = 21min,
        .MAX_DEACTIVATE_PER_BLOCK = 1,
        .HAVE_STORAGE_SERVER = false,
        .HAVE_SESSION_ROUTER = false,
        .HAVE_LOKINET = false,
        .TARGET_BLOCK_TIME = TARGET_BLOCK_TIME,
        .PULSE_STAGE_TIMEOUT = 10s,
        .PULSE_ROUND_TIMEOUT = 30s,
        .PULSE_MAX_START_ADJUSTMENT = 15s,
        .PULSE_MINER_FALLBACK_ROUNDS = 2,   // 2 * 30s = 60s: survival mode - resume fast via authorized fallback signer to protect SN uptime credit (HF22)
        .FALLBACK_MINER_PUBKEYS = fallback_miner_pubkeys,
        .COMMITTEE_BLS_PUBKEYS = committee_bls_pubkeys,
        .COMMITTEE_N = committee_bls_pubkeys.size(),
        .COMMITTEE_K = (2 * committee_bls_pubkeys.size() + 2) / 3,  // ceil(2N/3)
        .COMMITTEE_GATE_ADDRESS = committee_gate_address,
        .COMMITTEE_GATE_CHAIN_ID = 4663,  // RH mainnet EVM chain id (the gate's own chain)
        .PULSE_MIN_SERVICE_NODES = 12,
        .BATCHING_INTERVAL = 20,
        .MIN_BATCH_PAYMENT_AMOUNT = 100'000'000,        // 0.1 XEQM (COIN = 1e9)
        .BATCHING_INTERVAL_V2 = 10080,                  // 7 days at 60s blocks
        .MIN_BATCH_PAYMENT_AMOUNT_V2 = 1'000'000'000,   // 1 XEQM (10x prior)
        .LIMIT_BATCH_OUTPUTS = 15,
        .SERVICE_NODE_PAYABLE_AFTER_BLOCKS = 4,
        .DEREGISTRATION_LOCK_DURATION = 7 * 24h,
        .DEREGISTRATION_LOCK_DURATION_V2 = 14 * 24h,
        .UNLOCK_DURATION = 14 * 24h,
        .HARDFORK_DEREGISTRATION_GRACE_PERIOD = 5 * 24h / TARGET_BLOCK_TIME,
        .HISTORY_ARCHIVE_INTERVAL = 10'000,
        .HISTORY_ARCHIVE_KEEP_WINDOW = 2 * 365 * 24h / TARGET_BLOCK_TIME,  // 2yrs worth
        .HISTORY_RECENT_KEEP_WINDOW = 65,
        .ETH_EXIT_BUFFER = 1h / TARGET_BLOCK_TIME,
        .ETH_DEREG_BUFFER = 1h / TARGET_BLOCK_TIME,
        // .ETHEREUM_CHAIN_ID = 42161,  // Arbitrum One
        .ETHEREUM_CHAIN_ID = 421614,  // Arbitrum Sepolia
        .ETHEREUM_REWARDS_CONTRACT = "0x5FC8d32690cc91D4c39d9d3abcBD16989F875707",// "0x0B5C58A27A41D5fE3FF83d74060d761D7dDDc1D2",
        .ETHEREUM_POOL_CONTRACT = "0x9fE46736679d2D9a65F0992F2272dE9f3c7fa6e0",// "0x8D69Bb9D7b03993234bfd221aCB391Db597a920a",
        // Update every ~10 minutes with an Arbitrum ~250ms block time:
        .L2_REWARD_POOL_UPDATE_BLOCKS = 10min / config::L2_BLOCK_TIME / 4,
        // The default is 70s behind with an Arbitrum ~250ms block time, so that pulse nodes using
        // 1min update period will work (with a few seconds for provider and request latencies).
        .L2_TRACKER_SAFE_BLOCKS = 70s / config::L2_BLOCK_TIME,
        // This relatively infrequent check is only for handling highly unusual cleanup cases where
        // a L2 disruption or bug between the contract and oxend results in oxend service nodes
        // state having nodes that *don't* exist in the contract (or vice versa) for some reason.
        .L2_NODE_LIST_PURGE_BLOCKS = 1h / config::L2_BLOCK_TIME / 2,
        .L2_NODE_LIST_PURGE_MIN_OXEN_AGE = 24h / TARGET_BLOCK_TIME,
        .DEFAULT_STAKING_URL = ""sv,
};

}  // namespace cryptonote::config::mainnet
