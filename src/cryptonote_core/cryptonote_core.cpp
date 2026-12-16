// Copyright (c) 2014-2019, The Monero Project
// Copyright (c)      2018, The Loki Project
//
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without modification, are
// permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this list of
//    conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice, this list
//    of conditions and the following disclaimer in the documentation and/or other
//    materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its contributors may be
//    used to endorse or promote products derived from this software without specific
//    prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL
// THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
// STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
// THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
// Parts of this file are originally copyright (c) 2012-2013 The Cryptonote developers

#include <fmt/color.h>
#include <fmt/std.h>
#include <oxenmq/fmt.h>
#include <sodium.h>
#include <sqlite3.h>

#ifdef ENABLE_SYSTEMD
extern "C" {
#include <systemd/sd-daemon.h>
}
#endif

#include <boost/algorithm/string.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_set>
#include <vector>

#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "blockchain_db/blockchain_db.h"
#include "blockchain_db/sqlite/db_sqlite.h"
#include "bls/bls_crypto.h"
#include "checkpoints/checkpoints.h"
#include "common/command_line.h"
#include "common/exception.h"
#include "common/file.h"
#include "common/guts.h"
#include "common/notify.h"
#include "common/sha256sum.h"
#include "common/threadpool.h"
#include "common/tracy_shim.h"
#include "crypto/crypto.h"
#include "crypto/hash-ops.h"
#include "cryptonote_basic/hardfork.h"
#include "cryptonote_config.h"
#include "cryptonote_core.h"
#include "blockchain_db/history.h"
#include "epee/memwipe.h"
#include "epee/net/local_ip.h"
#include "epee/string_tools.h"
#include "epee/warnings.h"
#include "logging/oxen_logger.h"
#include "network_config/mocknet.h"
#include "ringct/rctSigs.h"
#include "ringct/rctTypes.h"
#include "uptime_proof.h"
#include "version.h"

DISABLE_VS_WARNINGS(4355)

#define BAD_SEMANTICS_TXES_MAX_SIZE 100

// basically at least how many bytes the block itself serializes to without the miner tx
#define BLOCK_SIZE_SANITY_LEEWAY 100

namespace cryptonote {

static auto logcat = log::Cat("cn");
static auto omqlogcat = log::Cat("omq");

const command_line::arg_flag arg_keep_fakechain{
        "keep-fakechain", "Don't delete any existing database when in fakechain mode."};
const command_line::arg_descriptor<difficulty_type> arg_fixed_difficulty = {
        "fixed-difficulty", "Fixed difficulty used for testing.", 0};
const command_line::arg_flag arg_dev_allow_local{
        "dev-allow-local-ips",
        "Allow a local IPs for local and received service node public IP (for local testing only)"};
const command_line::arg_descriptor<std::string> arg_data_dir{
        "data-dir", "Specify data directory"s, [](network_type nettype) {
            fs::path base = tools::get_default_data_dir();
            if (auto subdir = cryptonote::network_config_subdir(nettype); !subdir.empty())
                base /= subdir;
            return tools::path_to_str(base);
        }};
const command_line::arg_flag arg_offline = {
        "offline", "Do not listen for peers, nor connect to any"};
const command_line::arg_descriptor<size_t> arg_block_download_max_size = {
        "block-download-max-size",
        "Set maximum size of block download queue in bytes (0 for default)",
        0};

static const command_line::arg_flag arg_test_drop_download = {
        "test-drop-download",
        "For net tests: in download, discard ALL blocks instead checking/saving them (very fast)"};
static const command_line::arg_descriptor<uint64_t> arg_test_drop_download_height = {
        "test-drop-download-height",
        "Like test-drop-download but discards only after around certain height",
        0};
static const command_line::arg_descriptor<uint64_t> arg_max_sync_height = {
        "debug-max-sync-height",
        "DEBUG option: rejects any incoming blocks with heights >= the given value",
        0};
static const command_line::arg_descriptor<uint64_t> arg_fast_block_sync = {
        "fast-block-sync", "Sync up most of the way by using embedded, known block hashes.", 1};
static const command_line::arg_descriptor<uint64_t> arg_prep_blocks_threads = {
        "prep-blocks-threads",
        "Max number of threads to use when preparing block hashes in groups.",
        4};
static const command_line::arg_flag arg_show_time_stats = {
        "show-time-stats", "Show time-stats when processing blocks/txs and disk synchronization."};
static const command_line::arg_descriptor<size_t> arg_block_sync_size = {
        "block-sync-size",
        "How many blocks to sync at once during chain synchronization (0 = adaptive).",
        0};
static const command_line::arg_flag arg_pad_transactions = {
        "pad-transactions",
        "Pad relayed transactions to help defend against traffic volume analysis"};
static const command_line::arg_descriptor<size_t> arg_max_txpool_weight = {
        "max-txpool-weight", "Set maximum txpool weight in bytes.", DEFAULT_MEMPOOL_MAX_WEIGHT};
static const command_line::arg_flag arg_service_node = {
        "service-node", "Run as a service node, option 'service-node-public-ip' must be set"};
static const command_line::arg_descriptor<std::string> arg_public_ip = {
        "service-node-public-ip",
        "Public IP address on which this service node's services (such as the Session "
        "storage server) are accessible. This IP address will be advertised to the "
        "network via the service node uptime proofs. Required if operating as a "
        "service node."};
static const command_line::arg_descriptor<uint16_t> arg_storage_server_port = {
        "storage-server-port", "Deprecated option, ignored.", 0};
static const command_line::arg_descriptor<uint16_t> arg_quorumnet_port = {
        "quorumnet-port",
        "The port on which this service node listen for direct connections from other "
        "service nodes for quorum messages.  The port must be publicly reachable "
        "on the `--service-node-public-ip' address and binds to the p2p IP address."
        " Only applies when running as a service node.",
        [](cryptonote::network_type nettype) { return get_config(nettype).QNET_DEFAULT_PORT; }};
static const command_line::arg_flag arg_omq_quorumnet_public{
        "lmq-public-quorumnet",
        "Allow the curve-enabled quorumnet address (for a Service Node) to be used for public RPC "
        "commands as if passed to --lmq-curve-public. "
        "Note that even without this option the quorumnet port can be used for RPC commands by "
        "--lmq-admin and --lmq-user pubkeys."};
static const command_line::arg_descriptor<std::string> arg_fallback_signer_key_file = {
        "fallback-signer-key-file",
        "Path to a file holding the hex secret key (64 hex chars, keep it 0600) that authorizes "
        "this daemon to sign HF22 fallback blocks; its public key must be listed in the "
        "network's FALLBACK_MINER_PUBKEYS"};
static const command_line::arg_descriptor<uint32_t> arg_fallback_signer_delay_rounds = {
        "fallback-signer-delay-rounds",
        "Pulse rounds to hold back past the fallback timestamp before this daemon signs a "
        "fallback block (0 = primary signer; give each backup signer a larger value)",
        0};
// Deprecated aliases for the two options above. RandomX/PoW mining was retired; these blocks are
// signed, not mined, so the options were renamed to --fallback-signer-*. The old names are kept so
// existing fleet configs keep working; using one emits a deprecation warning.
static const command_line::arg_descriptor<std::string> arg_fallback_miner_key_file = {
        "fallback-miner-key-file",
        "Deprecated alias for --fallback-signer-key-file."};
static const command_line::arg_descriptor<uint32_t> arg_fallback_miner_delay_rounds = {
        "fallback-miner-delay-rounds",
        "Deprecated alias for --fallback-signer-delay-rounds.",
        0};
static const command_line::arg_descriptor<std::vector<std::string>> arg_l2_provider = {
        "l2-provider",
        "Specify a provider HTTP or HTTPS URL to which this service node will query the Ethereum "
        "L2 blockchain when tracking the rewards smart contract. Required if operating as a "
        "service node. Can be specified multiple times to add backup providers."};

// Floating point duration, to which all integer durations are implicitly convertible
using dseconds = std::chrono::duration<double>;

static const command_line::arg_descriptor<double> arg_l2_refresh = {
        "l2-refresh",
        "Specify the time (in seconds) between refreshes of the Ethereum L2 provider current state",
        dseconds{ETH_L2_DEFAULT_REFRESH}.count()};
static const command_line::arg_descriptor<double> arg_l2_timeout = {
        "l2-timeout",
        "Specify the timeout (in seconds) for requests to the L2 provider current state; if "
        "multiple providers are configured then after a timeout the next provider will be tried.",
        dseconds{ETH_L2_DEFAULT_REQUEST_TIMEOUT}.count()};
static const command_line::arg_descriptor<int> arg_l2_max_logs = {
        "l2-max-logs",
        "Specify the maximum number of logs we will request at once in a single request to the L2 "
        "provider.  If more logs are needed than this at once then multiple requests will be used.",
        ETH_L2_DEFAULT_MAX_LOGS};
static const command_line::arg_descriptor<double> arg_l2_update_cooldown = {
        "l2-update-cooldown",
        "Specify the minimum time between log update requests to the L2 provider.",
        dseconds{ETH_L2_DEFAULT_UPDATE_COOLDOWN}.count()};
static const command_line::arg_descriptor<double> arg_l2_check_interval = {
        "l2-check-interval",
        "When multiple L2 providers are specified, this specifies how often (in seconds) all of "
        "them should be checked to see if they are synced and, if not, switch to a backup "
        "provider. Earlier L2 providers will be preferred when all providers are reasonably close",
        dseconds{ETH_L2_DEFAULT_CHECK_INTERVAL}.count()};
static const command_line::arg_descriptor<int> arg_l2_check_threshold = {
        "l2-check-threshold",
        "When multiple L2 providers are specified, this is the threshold (in number of blocks) "
        "behind the best provider height before we consider a given provider out of sync",
        ETH_L2_DEFAULT_CHECK_THRESHOLD};
static const command_line::arg_flag arg_l2_skip_chainid = {
        "l2-skip-chainid",
        "Skips the oxend startup chainId check that ensures the configured L2 provider(s) are "
        "providing data for the the correct L2 chain."};
static const command_line::arg_descriptor<std::string> arg_l2_proxy = {
        "l2-proxy",
        "Enables this node to act as an L2 state proxy.  This option takes a filename containing "
        "service node Ed25519 pubkeys (one per line) that are allowed to access this node's L2 "
        "state.  Listed service nodes can then use l2-provider=oxend://IP:PORT/PUBKEY to "
        "retrieve information from this oxend as their L2 provider. If this node is running in "
        "service node mode, PORT will be the quorumnet port (22025 by default on mainnet); for "
        "non-service the --lmq-curve option should be used to configure the listening address.",
        ""};
static const command_line::arg_descriptor<std::vector<std::string>> arg_l2_oxend = {
        "l2-oxend",
        "Specify the address (\"IP:PORT/PUBKEY\", or \"ipc://PATH.sock\") of another oxend to use "
        "as an L2 information proxy.  The remote oxend must be running with the `--l2-proxy` "
        "option and must have listed this node's pubkey in its allowed pubkey file. Can be "
        "specified multiple times to add redundant oxend L2 information sources. This option "
        "cannot be used with --l2-provider or --l2-proxy options and other --l2-... options are "
        "ignored when this option is enabled."};

static const command_line::arg_descriptor<std::string> arg_block_notify = {
        "block-notify",
        "Run a program for each new block, '%s' will be replaced by the block hash",
        ""};
static const command_line::arg_flag arg_prune_blockchain = {"prune-blockchain", "Prune blockchain"};
static const command_line::arg_flag arg_shared_chain_writer = {
        "shared-chain-writer",
        "Mark this daemon as the writer for a shared per-host chain: it persists service node state "
        "frequently so that read-only readers (--db-readonly) on the same host stay close to the tip. "
        "Has no effect on daemons without shared-chain readers."};
static const command_line::arg_descriptor<std::string> arg_shared_chain_dir = {
        "shared-chain-dir",
        "Directory holding the shared per-host chain (blocks, ons.db, sqlite.db and the writer lock). "
        "When set, several daemons on one host share this one chain while each keeps its own --data-dir "
        "for its service node keys and p2p state. Empty (the default) keeps the chain in --data-dir as "
        "before.",
        ""};
static const command_line::arg_flag arg_shared_chain_promote = {
        "shared-chain-promote",
        "For a read-only shared per-host chain reader (--db-readonly): poll the host-local writer "
        "lock and, when the writer is gone and the lock can be taken, re-exec this daemon in writer "
        "mode to take over the chain. Has no effect without --db-readonly."};
static const command_line::arg_descriptor<uint64_t> arg_shared_chain_promote_grace = {
        "shared-chain-promote-grace",
        "Seconds a promotable reader waits after startup before first attempting the writer lock, so "
        "an eagerly-started keyless writer wins a cold-start race and service nodes defer to it. "
        "Only meaningful with --shared-chain-promote.",
        30};
// Internal: set by the promotion re-exec so the new writer process adopts the inherited (already
// held) lock descriptor instead of opening and acquiring a fresh one. Not for direct use.
static const command_line::arg_descriptor<int> arg_shared_chain_lock_fd = {
        "shared-chain-lock-fd", "", -1};
static const command_line::arg_descriptor<uint64_t> arg_shared_chain_reclaim_timeout = {
        "shared-chain-reclaim-timeout",
        "Seconds a designated shared per-host chain writer (--shared-chain-writer started fresh, e.g. "
        "the dedicated host writer) waits, when it restarts and finds the lock held by a PROMOTED "
        "failover writer, to reclaim leadership: it asks the promoted writer to step down and takes "
        "the freed lock, instead of failing because the lock is held. 0 disables this (the writer "
        "fails as it did before). Only meaningful with --shared-chain-writer.",
        45};
static const command_line::arg_descriptor<uint64_t> arg_shared_chain_startup_fence = {
        "shared-chain-startup-fence-secs",
        "Seconds a shared per-host chain writer (--shared-chain-writer) may spend starting up, before "
        "its first self-fence heartbeat, until the self-fence watchdog treats it as hung and exits it. "
        "The one-time service-node-list rescan runs in this window, so this is generous by design; an "
        "early startup hang then frees the writer lock for a reader instead of holding it forever. "
        "Raise it on a host whose rescan legitimately takes longer; 0 disables the startup fence. Only "
        "meaningful with --shared-chain-writer.",
        600};
// Test-only fault injection: a shared-chain writer stops heartbeating its self-fence watchdog after
// this many seconds of uptime, so the watchdog fences and exits the process. Hidden; 0 = off.
static const command_line::arg_descriptor<uint64_t> arg_shared_chain_debug_stall = {
        "shared-chain-debug-stall-secs", "", 0};
static const command_line::arg_descriptor<std::string> arg_reorg_notify = {
        "reorg-notify",
        "Run a program for each reorg, '%s' will be replaced by the split height, "
        "'%h' will be replaced by the new blockchain height, and '%n' will be "
        "replaced by the number of new blocks in the new chain",
        ""};
static const command_line::arg_flag arg_keep_alt_blocks{
        "keep-alt-blocks", "Keep alternative blocks on restart"};

static const command_line::arg_descriptor<uint64_t> arg_store_quorum_history = {
        "store-quorum-history",
        "Store the service node quorum history for the last N blocks to allow historic quorum "
        "lookups "
        "(e.g. by a block explorer).  Specify the number of blocks of history to store, or 1 to "
        "store "
        "the entire history.  Requires considerably more memory and block chain storage.",
        0};
static const command_line::arg_flag arg_disable_ip_check = {
        "disable-ip-check", "Disable the periodic Service Node IP check"};
static const command_line::arg_descriptor<std::string> arg_history = {
        "history",
        "How much block history (block bodies and transactions) to keep.  'full' (the default) "
        "keeps the entire chain; otherwise give a number of blocks, or a duration such as 2w, 3d "
        "or 12h, which is converted to blocks at the network's target block time.  The value must "
        "be at least 720 blocks; the node always keeps at least the minimum that block processing "
        "requires regardless of this setting.",
        "full"};

// Loads stubs that fail if invoked.  The stubs are replaced in the
// cryptonote_protocol/quorumnet.cpp glue code.
[[noreturn]] static void need_core_init(std::string_view stub_name) {
    throw oxen::traced<std::logic_error>(
            "Internal error: core callback initialization was not performed for "s +
            std::string(stub_name));
}

void (*long_poll_trigger)(tx_memory_pool& pool) = [](tx_memory_pool&) {
    need_core_init("long_poll_trigger"sv);
};
quorumnet_new_proc* quorumnet_new = [](core&, pulse::pulse) -> void* {
    need_core_init("quorumnet_new"sv);
};
quorumnet_init_proc* quorumnet_init = [](core&, void*) { need_core_init("quorumnet_init"sv); };
quorumnet_delete_proc* quorumnet_delete = [](void*&) { need_core_init("quorumnet_delete"sv); };
quorumnet_relay_obligation_votes_proc* quorumnet_relay_obligation_votes =
        [](void*, const std::vector<service_nodes::quorum_vote_t>&) {
            need_core_init("quorumnet_relay_obligation_votes"sv);
        };
quorumnet_relay_checkpoint_votes_proc* quorumnet_relay_checkpoint_votes =
        [](void*, const std::vector<service_nodes::quorum_vote_t>&) {
            need_core_init("quorumnet_relay_checkpoint_votes"sv);
        };
quorumnet_send_blink_proc* quorumnet_send_blink =
        [](core&, const std::string&) -> std::future<std::pair<blink_result, std::string>> {
    need_core_init("quorumnet_send_blink"sv);
};
quorumnet_pulse_relay_message_to_quorum_proc* quorumnet_pulse_relay_message_to_quorum =
        [](void*, pulse::message const&, service_nodes::quorum const&, bool) -> void {
    need_core_init("quorumnet_pulse_relay_message_to_quorum"sv);
};

//-----------------------------------------------------------------------------------------------
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wuninitialized"
core::core() :
        mempool(blockchain),
        service_node_list(blockchain),
        blockchain(mempool, service_node_list),
        m_quorum_cop(*this),
        miner{[this](const cryptonote::block& b,
                     uint64_t height,
                     unsigned int threads,
                     crypto::hash& hash) {
                  hash = cryptonote::get_block_longhash_w_blockchain(
                          m_nettype, &blockchain, b, height, threads);
                  return true;
              },
              [this](block& b, block_verification_context& bvc) {
                  return handle_block_found(b, bvc);
              },
              [this]<typename... Args>(Args&&... args) {
                  return blockchain.create_next_miner_block_template(std::forward<Args>(args)...);
              }},
        m_pprotocol(&m_protocol_stub),
        m_starter_message_showed(false),
        m_target_blockchain_height(0),
        m_last_json_checkpoints_update(0),
        m_nettype(network_type::UNDEFINED),
        m_last_storage_server_ping(0),
        m_last_lokinet_ping(0),
        m_last_srouter_ping{0},
        m_pad_transactions(false),
        ss_version{0},
        lokinet_version{0},
        srouter_version{0} {
#pragma GCC diagnostic pop
    m_checkpoints_updating.clear();
}
void core::set_cryptonote_protocol(i_cryptonote_protocol* pprotocol) {
    if (pprotocol)
        m_pprotocol = pprotocol;
    else
        m_pprotocol = &m_protocol_stub;
}
//-----------------------------------------------------------------------------------------------
bool core::update_checkpoints_from_json_file() {
    if (m_checkpoints_updating.test_and_set())
        return true;

    // load json checkpoints every 10min and verify them with respect to what blocks we already have
    bool res = true;
    if (time(NULL) - m_last_json_checkpoints_update >= 600) {
        res = blockchain.update_checkpoints_from_json_file(m_checkpoints_path);
        m_last_json_checkpoints_update = time(NULL);
    }
    m_checkpoints_updating.clear();

    // if anything fishy happened getting new checkpoints, bring down the house
    if (!res) {
        graceful_exit();
    }
    return res;
}
//-----------------------------------------------------------------------------------
void core::stop() {
    miner.stop();
    blockchain.cancel();
}
//-----------------------------------------------------------------------------------
void core::init_options(boost::program_options::options_description& desc) {
    command_line::add_arg(desc, arg_data_dir);

    command_line::add_arg(desc, arg_test_drop_download);
    command_line::add_arg(desc, arg_test_drop_download_height);
    command_line::add_arg(desc, arg_max_sync_height);
    command_line::add_network_args(desc);
    command_line::add_arg(desc, arg_keep_fakechain);
    command_line::add_arg(desc, arg_fixed_difficulty);
    command_line::add_arg(desc, arg_dev_allow_local);
    command_line::add_arg(desc, arg_prep_blocks_threads);
    command_line::add_arg(desc, arg_fast_block_sync);
    command_line::add_arg(desc, arg_show_time_stats);
    command_line::add_arg(desc, arg_block_sync_size);
    command_line::add_arg(desc, arg_offline);
    command_line::add_arg(desc, arg_block_download_max_size);
    command_line::add_arg(desc, arg_max_txpool_weight);
    command_line::add_arg(desc, arg_service_node);
    command_line::add_arg(desc, arg_public_ip);
    command_line::add_arg(desc, arg_l2_provider);
    command_line::add_arg(desc, arg_l2_refresh);
    command_line::add_arg(desc, arg_l2_timeout);
    command_line::add_arg(desc, arg_l2_max_logs);
    command_line::add_arg(desc, arg_l2_check_interval);
    command_line::add_arg(desc, arg_l2_check_threshold);
    command_line::add_arg(desc, arg_l2_update_cooldown);
    command_line::add_arg(desc, arg_l2_skip_chainid);
    command_line::add_arg(desc, arg_l2_proxy);
    command_line::add_arg(desc, arg_l2_oxend);
    command_line::add_arg(desc, arg_storage_server_port);
    command_line::add_arg(desc, arg_quorumnet_port);
    command_line::add_arg(desc, arg_fallback_signer_key_file);
    command_line::add_arg(desc, arg_fallback_signer_delay_rounds);
    command_line::add_arg(desc, arg_fallback_miner_key_file);      // deprecated alias
    command_line::add_arg(desc, arg_fallback_miner_delay_rounds);  // deprecated alias

    command_line::add_arg(desc, arg_pad_transactions);
    command_line::add_arg(desc, arg_block_notify);
#if 0  // TODO(oxen): Pruning not supported because of Service Node List
    command_line::add_arg(desc, arg_prune_blockchain);
#endif
    command_line::add_arg(desc, arg_reorg_notify);
    command_line::add_arg(desc, arg_keep_alt_blocks);

    command_line::add_arg(desc, arg_store_quorum_history);
    command_line::add_arg(desc, arg_history);
    command_line::add_arg(desc, arg_omq_quorumnet_public);
    command_line::add_arg(desc, arg_disable_ip_check);
    command_line::add_arg(desc, arg_shared_chain_writer);
    command_line::add_arg(desc, arg_shared_chain_dir);
    command_line::add_arg(desc, arg_shared_chain_promote);
    command_line::add_arg(desc, arg_shared_chain_promote_grace);
    command_line::add_arg(desc, arg_shared_chain_reclaim_timeout);
    command_line::add_arg(desc, arg_shared_chain_startup_fence);
    command_line::add_arg(desc, arg_shared_chain_lock_fd);
    command_line::add_arg(desc, arg_shared_chain_debug_stall);

    mocknet_add_cli_arg(desc);
    miner::init_options(desc);
    BlockchainDB::init_options(desc);
}
//-----------------------------------------------------------------------------------------------
bool core::handle_command_line(const boost::program_options::variables_map& vm) {
    if (m_nettype != network_type::FAKECHAIN)
        m_nettype = command_line::get_network(vm);

    m_check_uptime_proof_interval.interval(get_net_config().UPTIME_PROOF_CHECK_INTERVAL);

    try {
        m_history = parse_history(command_line::get_arg(vm, arg_history), m_nettype);
    } catch (const std::exception& e) {
        log::error(globallogcat, "Invalid --history value: {}", e.what());
        return false;
    }

    m_config_folder = tools::utf8_path(command_line::get_arg(vm, arg_data_dir));

    test_drop_download_height(command_line::get_arg(vm, arg_test_drop_download_height));
    blockchain.max_sync_height(get_arg(vm, arg_max_sync_height));
    m_pad_transactions = get_arg(vm, arg_pad_transactions);
    m_offline = get_arg(vm, arg_offline);
    m_has_ip_check_disabled = get_arg(vm, arg_disable_ip_check);
    m_shared_chain_writer = get_arg(vm, arg_shared_chain_writer);
    if (auto scd = command_line::get_arg(vm, arg_shared_chain_dir); !scd.empty())
        m_shared_chain_folder = tools::utf8_path(scd);
    m_shared_chain_promote = get_arg(vm, arg_shared_chain_promote);
    m_shared_chain_reclaim_timeout =
            std::chrono::seconds{command_line::get_arg(vm, arg_shared_chain_reclaim_timeout)};
    m_shared_chain_debug_stall_secs = command_line::get_arg(vm, arg_shared_chain_debug_stall);
    // Fault injection is for test networks only.
    if (m_nettype == network_type::MAINNET && m_shared_chain_debug_stall_secs) {
        log::warning(logcat, "--shared-chain-debug-stall-secs is ignored on mainnet");
        m_shared_chain_debug_stall_secs = 0;
    }
    if (command_line::get_arg(vm, arg_test_drop_download) == true)
        test_drop_download();

    if (command_line::get_arg(vm, arg_dev_allow_local))
        service_node_list.debug_allow_local_ips = true;

    m_service_node = command_line::get_arg(vm, arg_service_node);

    if (!command_line::get_arg(vm, arg_l2_oxend).empty() &&
        (!command_line::get_arg(vm, arg_l2_provider).empty() ||
         !command_line::get_arg(vm, arg_l2_proxy).empty())) {
        log::error(globallogcat, "--l2-oxend cannot be used with --l2-provider or --l2-proxy");
        return false;
    }

    if (m_service_node) {
        /// TODO: parse these options early, before we start p2p server etc?
        m_quorumnet_port = command_line::get_arg(vm, arg_quorumnet_port);

        bool args_okay = true;
        if (m_quorumnet_port == 0) {
            log::error(
                    logcat,
                    "Quorumnet port cannot be 0; please specify a valid port to listen on with: "
                    "'--{} <port>'",
                    arg_quorumnet_port.name);
            args_okay = false;
        }

        const std::string pub_ip = command_line::get_arg(vm, arg_public_ip);
        if (pub_ip.size()) {
            if (!epee::string_tools::get_ip_int32_from_string(m_sn_public_ip, pub_ip)) {
                log::error(logcat, "Unable to parse IPv4 public address from: {}", pub_ip);
                args_okay = false;
            }

            if (!epee::net_utils::is_ip_public(m_sn_public_ip)) {
                if (service_node_list.debug_allow_local_ips) {
                    log::warning(
                            logcat,
                            "Address given for public-ip is not public; allowing it because "
                            "dev-allow-local-ips was specified. This service node WILL NOT WORK ON "
                            "THE PUBLIC OXEN NETWORK!");
                } else {
                    log::error(
                            logcat,
                            "Address given for public-ip is not public: {}",
                            epee::string_tools::get_ip_string_from_int32(m_sn_public_ip));
                    args_okay = false;
                }
            }
        } else {
            log::error(
                    logcat,
                    "Please specify an IPv4 public address which the service node & storage server "
                    "is accessible from with: '--{} <ip address>'",
                    arg_public_ip.name);
            args_okay = false;
        }

        if (command_line::get_arg(vm, arg_l2_provider).empty() &&
            command_line::get_arg(vm, arg_l2_oxend).empty()) {
            // XEQ: L2 connectivity is only required when the ETH transition HF (hf20_eth_transition)
            // is actually present in this network's hard fork schedule. XEQM mainnet/testnet uses
            // native XEQM staking and never activates hf20_eth_transition, so no L2 is needed.
            // We intentionally avoid a raw enum-value comparison because hf22_sn_policy has a
            // higher numeric value than hf21_eth even though it is unrelated to ETH staking.
            auto [eth_hf_start, _unused] = get_hard_fork_heights(m_nettype, hf::hf20_eth_transition);
            if (eth_hf_start.has_value()) {
                log::error(
                        logcat,
                        "At least one ethereum L2 provider (or L2 oxend proxy) must be specified "
                        "for a service node");
                args_okay = false;
            }
        }

        if (!args_okay) {
            log::error(
                    logcat,
                    "IMPORTANT: One or more required service node-related configuration "
                    "settings/options were omitted or invalid please fix them and restart oxend.");
            return false;
        }
    }

    if (!mocknet_read_cli_for_mocknet_arg(vm, m_service_node))
        return false;

    {
        auto key_file = command_line::get_arg(vm, arg_fallback_signer_key_file);
        uint32_t delay_rounds = command_line::get_arg(vm, arg_fallback_signer_delay_rounds);
        // Deprecated --fallback-miner-* aliases: prefer the new names, fall back to the old ones
        // (with a warning) so existing configs keep working.
        if (key_file.empty()) {
            auto old_key = command_line::get_arg(vm, arg_fallback_miner_key_file);
            if (!old_key.empty()) {
                log::warning(
                        logcat,
                        "--fallback-miner-key-file is deprecated; use --fallback-signer-key-file");
                key_file = old_key;
            }
        }
        if (command_line::is_arg_defaulted(vm, arg_fallback_signer_delay_rounds) &&
            !command_line::is_arg_defaulted(vm, arg_fallback_miner_delay_rounds)) {
            log::warning(
                    logcat,
                    "--fallback-miner-delay-rounds is deprecated; use "
                    "--fallback-signer-delay-rounds");
            delay_rounds = command_line::get_arg(vm, arg_fallback_miner_delay_rounds);
        }
        if (!key_file.empty()) {
            m_fallback_miner_delay_rounds = delay_rounds;
            if (!load_fallback_miner_key(tools::utf8_path(key_file)))
                return false;
        }
        if (get_net_config().FALLBACK_MINER_PUBKEYS.empty() &&
            get_hard_fork_heights(m_nettype, hf::hf22_sn_policy).first)
            log::warning(
                    logcat,
                    "FALLBACK_MINER_PUBKEYS is empty for this network: no fallback signer blocks "
                    "will be accepted once HF22 activates");
    }

    return true;
}
//-----------------------------------------------------------------------------------------------

static std::string time_ago_str(time_t now, time_t then) {
    if (then >= now)
        return "now"s;
    if (then == 0)
        return "never"s;
    int seconds = now - then;
    if (seconds >= 60)
        return std::to_string(seconds / 60) + "m" + std::to_string(seconds % 60) + "s";
    return std::to_string(seconds % 60) + "s";
}

// Returns a bool on whether the service node is currently active
bool core::is_active_sn() const {
    auto info = get_my_sn_info();
    return (info && info->is_active());
}

// Returns the service nodes info
std::shared_ptr<const service_nodes::service_node_info> core::get_my_sn_info() const {
    const auto& pubkey = get_service_keys().pub;
    auto states = service_node_list.get_service_node_list_state({pubkey});
    if (states.empty())
        return nullptr;
    else {
        return states[0].info;
    }
}

// Returns a string for systemd status notifications such as:
// Height: 1234567, SN: active, proof: 55m12s, storage: 4m48s, lokinet: 47s
std::string core::get_status_string() const {
    std::string s;
    s.reserve(128);
    s += 'v';
    s += OXEN_VERSION_STR;
    s += "; Height: ";
    s += std::to_string(blockchain.get_current_blockchain_height());
    s += ", SN: ";
    if (!service_node())
        s += "no";
    else {
        const auto& pubkey = get_service_keys().pub;
        auto states = service_node_list.get_service_node_list_state({pubkey});
        if (states.empty())
            s += "not registered";
        else {
            auto& info = *states[0].info;
            if (!info.is_fully_funded())
                s += "awaiting contr.";
            else if (info.is_active())
                s += "active";
            else if (info.is_decommissioned())
                s += "decomm.";

            uint64_t last_proof = 0;
            service_node_list.access_proof(
                    pubkey, [&](auto& proof) { last_proof = proof.timestamp; });
            s += ", proof: ";
            time_t now = std::time(nullptr);
            s += time_ago_str(now, last_proof);
            s += ", ss: ";
            s += time_ago_str(now, m_last_storage_server_ping);
            s += ", sr: ";
            s += time_ago_str(now, m_last_srouter_ping);
            s += ", ln: ";
            s += time_ago_str(now, m_last_lokinet_ping);
        }
    }
    return s;
}

template <typename Duration>
static Duration as_duration(double seconds) {
    return std::chrono::duration_cast<Duration>(dseconds(seconds));
}

//-----------------------------------------------------------------------------------------------
bool core::init(
        const boost::program_options::variables_map& vm,
        const cryptonote::test_options* test_options,
        const GetCheckpointsCallback& get_checkpoints /* = nullptr */,
        const std::atomic<bool>* abort) {
    ZoneScoped;
    start_time = std::time(nullptr);

    if (test_options != NULL)
        m_nettype = network_type::FAKECHAIN;

    bool r = handle_command_line(vm);
    /// Currently terminating before blockchain is initialized results in a crash
    /// during deinitialization... TODO: fix that
    CHECK_AND_ASSERT_MES(r, false, "Failed to apply command line options.");

    size_t max_txpool_weight = command_line::get_arg(vm, arg_max_txpool_weight);
    bool const prune_blockchain = false; /* command_line::get_arg(vm, arg_prune_blockchain); */
    bool keep_alt_blocks = command_line::get_arg(vm, arg_keep_alt_blocks);

    r = init_service_keys();
    CHECK_AND_ASSERT_MES(r, false, "Failed to create or load service keys");
    if (m_service_node) {
        // Only use our service keys for our service node if we are running in SN mode:
        service_node_list.set_my_service_node_keys(&m_service_keys);
    }

    auto folder = m_config_folder;
    if (m_nettype == network_type::FAKECHAIN)
        folder /= "fake";

    // The shared per-host chain lives in its own directory when --shared-chain-dir is set, so several
    // daemons on one host share one chain (blocks, ons.db, sqlite.db and the writer lock) while each
    // keeps its own --data-dir for its service node keys and p2p state. Without the flag the chain
    // lives in the data directory exactly as before. Keys and p2p state always stay in m_config_folder.
    auto chain_folder = folder;
    if (!m_shared_chain_folder.empty()) {
        chain_folder = m_shared_chain_folder;
        if (m_nettype == network_type::FAKECHAIN)
            chain_folder /= "fake";
        // The chain is elsewhere, so nothing created the per-node data directory yet; the keys are
        // written into it below.
        if (std::error_code ec; !fs::is_directory(m_config_folder, ec) &&
                                !fs::create_directories(m_config_folder, ec) && ec) {
            log::error(
                    globallogcat,
                    "Failed to create data directory {}: {}",
                    m_config_folder,
                    ec.message());
            return false;
        }
    }

    // A daemon pointed at a shared per-host chain must declare its role, so it never opens the shared
    // chain read-write without taking the host-local writer lock. --shared-chain-writer is the writer;
    // --db-readonly is a reader (optionally promotable with --shared-chain-promote). Refuse the
    // ambiguous middle case rather than silently opening the shared chain read-write with no lock,
    // which two such daemons on one host could do at once and corrupt the chain.
    if (!m_shared_chain_folder.empty()) {
        const bool db_readonly = command_line::get_arg(vm, cryptonote::arg_db_readonly) != 0;
        if (!m_shared_chain_writer && !db_readonly) {
            log::error(
                    globallogcat,
                    "--shared-chain-dir requires a role: pass --shared-chain-writer to run as the "
                    "writer, or --db-readonly (optionally with --shared-chain-promote) to run as a "
                    "reader. Refusing to open the shared chain read-write without the writer lock.");
            return false;
        }
    }

    // The host-local writer lock path; shared by the writer block and the reader promotion monitor.
    // It lives with the shared chain so every daemon on the host contends for the same one. The chain
    // folder may not exist yet on a fresh start, and the lock is taken before the chain DB (which
    // would otherwise create it), so make sure it exists first.
    m_writer_lock_path = chain_folder / "writer.lock";
    // Writer-side auto-heal (P1): seed the SN-state epoch from the sidecar next to the chain, so a
    // reader does not spuriously reload at startup (its freshly-loaded blob matches this epoch) and
    // the writer continues its counter across restarts. Absent sidecar -> 0.
    if (auto e = shared_chain::read_sn_state_epoch(chain_folder)) {
        m_loaded_sn_state_epoch = *e;
        m_sn_state_epoch = *e;
    }
    if (m_shared_chain_writer) {
        if (std::error_code ec; !fs::is_directory(chain_folder, ec) &&
                                !fs::create_directories(chain_folder, ec) && ec) {
            log::error(
                    globallogcat,
                    "Failed to create shared chain directory {}: {}",
                    chain_folder,
                    ec.message());
            return false;
        }
    }

    // Shared per-host chain writer: take the host-local writer lock before opening the chain
    // read-write, so exactly one daemon on the host ever writes it. The lock lives in the shared data
    // directory, so every node on the host contends for the same one. The kernel frees it when the
    // writer dies, and the self-fence watchdog exits a stalled writer, so either way the lock frees
    // for a reader to promote.
    if (m_shared_chain_writer) {
        // A promotion re-exec passes the inherited, already-held lock fd (>= 0); the new writer
        // adopts it instead of acquiring, so leadership is continuous across the execv. A normal
        // writer start has no inherited fd and acquires the lock here.
        const int inherited_lock_fd = command_line::get_arg(vm, arg_shared_chain_lock_fd);
        // A writer that adopted an inherited lock fd is a promoted (failover) writer; one that
        // acquires fresh is the designated writer. The distinction drives reclaim/step-down below.
        m_is_promoted_writer = inherited_lock_fd >= 0;
        if (inherited_lock_fd < 0 && command_line::get_arg(vm, cryptonote::arg_db_readonly) != 0) {
            log::error(
                    globallogcat, "--shared-chain-writer and --db-readonly cannot be used together");
            return false;
        }
        const auto& lock_path = m_writer_lock_path;
        if (inherited_lock_fd >= 0) {
            m_writer_lock = shared_chain::writer_lock::adopt(
                    lock_path, inherited_lock_fd, shared_chain::WRITER_ROLE_PROMOTED);
            if (!m_writer_lock) {
                log::error(
                        globallogcat,
                        "Shared per-host chain promotion re-exec did not inherit the writer lock on "
                        "fd {}; cannot become the writer.",
                        inherited_lock_fd);
                return false;
            }
            log::info(
                    globallogcat,
                    "Shared per-host chain: promoted to writer, adopted the inherited lock ({})",
                    lock_path);
        } else {
            m_writer_lock = std::make_unique<shared_chain::writer_lock>(
                    lock_path, shared_chain::WRITER_ROLE_PRIMARY);
            // If the lock is held by a promoted (failover) writer, reclaim leadership from it rather
            // than failing to start; otherwise (held by another designated writer, or reclaim
            // disabled) fail as before.
            if (!m_writer_lock->try_acquire() &&
                !reclaim_writer_lock_from_promoted(chain_folder, lock_path)) {
                log::error(
                        globallogcat,
                        "Another daemon already holds the shared per-host chain writer lock ({}); "
                        "this daemon cannot be the writer. Run it as a reader with --db-readonly "
                        "instead.",
                        lock_path);
                return false;
            }
            log::info(
                    globallogcat,
                    "Shared per-host chain: this daemon holds the writer lock ({})",
                    lock_path);
        }
        // Self-fence: a dedicated thread exits the process if the writer stops making progress for
        // longer than the fence timeout, which releases the lock (and the LMDB write mutex) so a
        // reader can promote. Exit hard, skipping any write-bearing clean shutdown.
        using namespace std::chrono_literals;
        // A generous startup grace fences a writer that hangs before its first heartbeat (e.g. wedged
        // in the one-time service-node-list rescan) so the lock frees for a reader; 0 disables it.
        const auto startup_fence =
                std::chrono::seconds{command_line::get_arg(vm, arg_shared_chain_startup_fence)};
        m_fence_watchdog = std::make_unique<shared_chain::fence_watchdog>(
                15s,
                2s,
                [] {
                    log::error(
                            globallogcat,
                            "Shared per-host chain writer self-fencing (stalled); exiting now");
                    oxen::log::flush();
                    std::_Exit(70);
                },
                startup_fence);
        m_fence_watchdog->start();
    }

    // A promotable reader (--db-readonly --shared-chain-promote) defers its first lock attempt by a
    // startup grace so a keyless writer that starts eagerly wins the lock on a simultaneous host
    // start; the service nodes then promote only if that writer is later lost (lock-preference).
    if (m_shared_chain_promote) {
        const uint64_t grace_s = command_line::get_arg(vm, arg_shared_chain_promote_grace);
        m_promote_grace_until = std::chrono::steady_clock::now() + std::chrono::seconds{grace_s};
    }

    auto db = init_blockchain_db(chain_folder, vm);
    if (!db)
        return false;

    auto ons_db_file_path = chain_folder / "ons.db";
    if (fs::exists(chain_folder / "lns.db"))
        ons_db_file_path = chain_folder / "lns.db";

    if (m_nettype == network_type::FAKECHAIN && !command_line::get_arg(vm, arg_keep_fakechain))
        fs::remove(ons_db_file_path);

    auto sqlite_db_file_path = chain_folder / "sqlite.db";
    if (m_nettype == network_type::FAKECHAIN) {
        sqlite_db_file_path = ":memory:";
    }

    if ((m_nettype == network_type::STAGENET || m_nettype == network_type::DEVNET) &&
        db->height() > 1) {
        // Hack to handle stage/devnet reboot by seeing if we have an old block at height 1:
        // if we do, we need to delete the blockchain database files and reinitialize the database.
        // (We can't properly pop blocks in such a case because the reboot changed the serialized
        // blockchain format, and even if we could, it's not worth the time because it'll pop all
        // the way back to empty anyway).
        auto block1_hash = get_block_hash(db->get_block_from_height(1));
        const std::vector<std::string_view> STAGENET_OLD_BLOCK1_HASHES = {
                "13633f8335998fe174f12752ea86d25636c9f777f441e9fa205ae4b8868e1f03"sv,
                "11597c2be5719701d8d1000cfccf46ef7b52a3d80573300d38aa5bf283b43b6a"sv,
                "efd64cb09bd3cadb127731d2919769314100d85e6d09fdcd022327e65d43e9f2"sv};
        const std::vector<std::string_view> DEVNET_OLD_BLOCK1_HASHES = {
                "a9ef652d2867cc663388136c2e18c6d7f3bcaccd3c8615e8d8bc838aa8aae191"sv,
                "2fc566f435bb0f70fd8d10eac54b229150470b3aaa02ca81104f1c7467a0d3a8"sv};

        auto* hashes = m_nettype == network_type::STAGENET ? &STAGENET_OLD_BLOCK1_HASHES
                     : m_nettype == network_type::DEVNET   ? &DEVNET_OLD_BLOCK1_HASHES
                                                           : nullptr;

        if (!hashes)
            return false;

        if (std::find(hashes->begin(), hashes->end(), tools::hex_guts(block1_hash)) !=
            hashes->end()) {
            log::warning(globallogcat, "Detected old stage/devnet data; resetting databases...");

            db->close();
            log::warning(globallogcat, "Removing blockchain database");
            db->remove_data_file(chain_folder / db->get_db_name());
            db.reset();
            log::warning(globallogcat, "Removing sqlite.db");
            fs::remove(sqlite_db_file_path);
            log::warning(globallogcat, "Removing ons.db");
            fs::remove(ons_db_file_path);

            db = init_blockchain_db(chain_folder, vm);
            if (!db)
                return false;
        }
    }

    // A shared per-host chain reader opens the reward database read-only (query_only, sharing the
    // writer's WAL) and does not create or upgrade its schema; the host writer owns it.
    auto sqliteDB = std::make_unique<cryptonote::BlockchainSQLite>(
            m_nettype, sqlite_db_file_path, db->is_read_only());

    // We need this hook to get added before the block hook below, so that it fires first and
    // catches the start of a reorg before the block hook fires for the block in the reorg.
    try {
        if (!command_line::is_arg_defaulted(vm, arg_reorg_notify))
            blockchain.hook_block_post_add([this,
                                            notify = tools::Notify(command_line::get_arg(
                                                    vm, arg_reorg_notify))](const auto& info) {
                if (!info.reorg)
                    return;
                auto h = blockchain.get_current_blockchain_height();
                notify.notify("%s", info.split_height, "%h", h, "%n", h - info.split_height);
            });
    } catch (const std::exception& e) {
        log::error(logcat, "Failed to parse reorg notify spec");
    }

    try {
        if (!command_line::is_arg_defaulted(vm, arg_block_notify))
            blockchain.hook_block_post_add([notify = tools::Notify(command_line::get_arg(
                                                    vm, arg_block_notify))](const auto& info) {
                notify.notify("%s", tools::hex_guts(get_block_hash(info.block)));
            });
    } catch (const std::exception& e) {
        log::error(logcat, "Failed to parse block rate notify spec");
    }

    cryptonote::test_options regtest_test_options{};
    for (auto& hf : get_hard_forks(network_type::MAINNET)) {
        regtest_test_options.hard_forks.push_back(hard_fork{
                hf.version,
                hf.snode_revision,
                regtest_test_options.hard_forks.size(),
                std::time(nullptr)});
    }

    // Service Nodes
    service_node_list.set_quorum_history_storage(
            command_line::get_arg(vm, arg_store_quorum_history));

    // NOTE: Implicit dependency. Service node list needs to be hooked before checkpoints.
    blockchain.hook_blockchain_detached(
            [this](const auto& info) { service_node_list.blockchain_detached(info.height); });
    blockchain.hook_init([this] { service_node_list.init(); });
    blockchain.hook_validate_miner_tx(
            [this](const auto& info) { service_node_list.validate_miner_tx(info); });
    blockchain.hook_alt_block_add(
            [this](const auto& info) { service_node_list.alt_block_add(info); });

    // NOTE: There is an implicit dependency on service node lists being hooked first!
    blockchain.hook_block_add(
            [this](const auto& info) { m_quorum_cop.block_add(info.block, info.txs); });
    blockchain.hook_blockchain_detached([this](const auto& info) {
        m_quorum_cop.blockchain_detached(info.height, info.by_pop_blocks);
    });

    blockchain.hook_block_post_add([this](const auto&) { update_omq_sns(); });

    // Checkpoints
    m_checkpoints_path = m_config_folder / JSON_HASH_FILE_NAME;

    sqlite3* ons_db = ons::init_oxen_name_system(ons_db_file_path, db->is_read_only());
    if (!ons_db)
        return false;

    init_oxenmq(vm);
    m_bls_aggregator = std::make_unique<eth::bls_aggregator>(*this);

    if (const auto l2_provider = command_line::get_arg(vm, arg_l2_provider); !l2_provider.empty()) {
        // We support both multiple --l2-provider options, each of which can be a delimited list, so
        // go extract all the actual values (and skip any empty ones, so that `--l2-provider ''` is
        // treat as not specifying the value at all).
        std::vector<std::string_view> provider_urls;
        for (const auto& provider : l2_provider) {
            auto urls = tools::split_any(provider, ", \t\n", /*trim=*/true);
            provider_urls.insert(provider_urls.end(), urls.begin(), urls.end());
        }

        if (provider_urls.empty()) {
            log::error(globallogcat, "--l2-provider value cannot be empty");
            return false;
        }

        std::chrono::milliseconds l2_refresh;

        // If this node is acting as a proxy and no explicit l2 refresh period is set then use
        // half the default (because the default is really meant for a single node and is too
        // long if other nodes are relying on results loaded into this node).
        if (command_line::is_arg_defaulted(vm, arg_l2_refresh) &&
            !command_line::get_arg(vm, arg_l2_proxy).empty())
            l2_refresh = std::chrono::milliseconds{ETH_L2_DEFAULT_REFRESH} / 2;
        else
            l2_refresh = as_duration<std::chrono::milliseconds>(
                    command_line::get_arg(vm, arg_l2_refresh));

        m_l2_tracker = std::make_unique<eth::L2Tracker>(
                *this,
                l2_refresh,
                as_duration<std::chrono::milliseconds>(
                        command_line::get_arg(vm, arg_l2_update_cooldown)));

        m_l2_tracker->provider->setTimeout(as_duration<std::chrono::milliseconds>(
                1000 * command_line::get_arg(vm, arg_l2_timeout)));
        m_l2_tracker->GETLOGS_MAX_BLOCKS = command_line::get_arg(vm, arg_l2_max_logs);
        m_l2_tracker->PROVIDERS_CHECK_INTERVAL = as_duration<std::chrono::milliseconds>(
                command_line::get_arg(vm, arg_l2_check_interval));
        m_l2_tracker->PROVIDERS_CHECK_THRESHOLD = command_line::get_arg(vm, arg_l2_check_threshold);

        if (auto whitelist = command_line::get_arg(vm, arg_l2_proxy); !whitelist.empty()) {
            try {
                m_l2_tracker->enable_proxy(*m_omq, tools::utf8_path(whitelist));
            } catch (const std::exception& e) {
                log::critical(globallogcat, "Failed to initialize L2 proxy: {}", e.what());
                return false;
            }

            if (m_service_node)
                log::info(
                        globallogcat,
                        fg(fmt::terminal_color::green) | fmt::emphasis::bold,
                        "Running as an L2 proxy reachable at:\n\t{}:{}/{}",
                        epee::string_tools::get_ip_string_from_int32(m_sn_public_ip),
                        m_quorumnet_port,
                        m_service_keys.pub_ed25519);
            else
                log::info(
                        globallogcat,
                        fg(fmt::terminal_color::green) | fmt::emphasis::bold,
                        "Running as an L2 proxy with pubkey {}",
                        m_service_keys.pub_ed25519);
        }

        size_t provider_count = 0;
        for (const auto& url : provider_urls) {
            try {
                m_l2_tracker->provider->addClient(
                        provider_count == 0 ? "Primary L2 provider"s
                                            : "Backup L2 provider #{}"_format(provider_count),
                        std::string{url});
                provider_count++;
            } catch (const std::exception& e) {
                log::critical(
                        globallogcat,
                        "Invalid l2-provider URL '{}': {}",
                        tools::trim_url(url),
                        e.what());
                return false;
            }
        }

        if (!command_line::get_arg(vm, arg_l2_skip_chainid)) {
            log::info(globallogcat, "Verifying L2 provider chain-id");
            if (!m_l2_tracker->check_chain_id())
                return false;  // the above already logs critical on failure
        }
    } else if (const auto l2_oxend = command_line::get_arg(vm, arg_l2_oxend); !l2_oxend.empty()) {

        // Allow both comma- or whitespace-separated values, and multiple config values:
        std::vector<std::string_view> proxy_addrs;
        for (const auto& proxy : l2_oxend) {
            auto urls = tools::split_any(proxy, ", \t\n", /*trim=*/true);
            proxy_addrs.insert(proxy_addrs.end(), urls.begin(), urls.end());
        }

        if (proxy_addrs.empty()) {
            log::error(globallogcat, "--l2-oxend value cannot be empty");
            return false;
        }

        // Take inputs as either:
        // IP:PORT/PUBKEY
        // ipc://PATH
        // For the latter, pubkey auth is not used and we'll just set the pubkey (for log
        // statements) to a dummy value such as "01000000000...00" where the "01" signifies the
        // 1st listed oxend proxy.

        std::vector<std::pair<oxenmq::address, crypto::ed25519_public_key>> proxies;
        for (const auto& addr : proxy_addrs) {
            try {
                if (addr.starts_with("ipc://"sv)) {
                    proxies.emplace_back(
                            oxenmq::address{addr}, crypto::null<crypto::ed25519_public_key>);
                } else {
                    // Let oxenmq parse the host:port/pubkey value (which can be hex, base32z,
                    // base64):
                    oxenmq::address a{"tcp+curve://{}"_format(addr)};

                    // We expect an *Ed* pubkey here (for convenience) but oxenmq takes a curve
                    // pubkey, so after parsing it we need to extract, convert, and replace it
                    // with the converted X pubkey.
                    assert(a.pubkey.size() == 32);
                    crypto::ed25519_public_key edpk;
                    std::memcpy(edpk.data(), a.pubkey.data(), 32);

                    if (0 !=
                        crypto_sign_ed25519_pk_to_curve25519(
                                reinterpret_cast<unsigned char*>(a.pubkey.data()), edpk.data()))
                        throw std::invalid_argument{"Invalid Ed25519 pubkey"};

                    proxies.emplace_back(std::move(a), std::move(edpk));
                }
            } catch (const std::invalid_argument& e) {
                log::error(globallogcat, "Invalid l2-oxend proxy address '{}': {}", addr, e.what());
                return false;
            }
        }

        m_l2_tracker = std::make_unique<eth::L2Tracker>(*this, proxies);
    }

    // NOTE: Provide a stub L2 tracker for fakechain. This is acceptable because our unit tests
    // _do not_ enter the ETH/BLS hardfork, so a stub L2 tracker works as we never invoke or rely on
    // it being configured correctly
    if (m_nettype == network_type::FAKECHAIN && !m_l2_tracker)
        m_l2_tracker = std::make_unique<eth::L2Tracker>(*this);

    r = blockchain.init(
            std::move(db),
            m_nettype,
            ons_db,
            sqliteDB.release(),
            m_l2_tracker.get(),
            (m_nettype == network_type::FAKECHAIN && !test_options) ? &regtest_test_options
                                                                    : test_options,
            command_line::get_arg(vm, arg_fixed_difficulty),
            get_checkpoints,
            abort);
    CHECK_AND_ASSERT_MES(r, false, "Failed to initialize blockchain storage");

    // Apply the configured block-history retention to the backend (M4b).  history == 0 (a full node,
    // the default) is a complete no-op on every backend; a limited history needs the SQLite backend
    // (the base BlockchainDB::set_history throws otherwise), and from here on the backend drops block
    // bodies and transactions that fall outside the window as the chain grows (trim-on-add).
    try {
        blockchain.db().set_history(m_history);
    } catch (const std::exception& e) {
        log::error(globallogcat, "Failed to apply --history setting: {}", e.what());
        return false;
    }
    if (uint64_t cur_height = blockchain.get_current_blockchain_height(); m_history == 0)
        log::info(globallogcat, "History: keeping full chain");
    else
        log::info(
                globallogcat,
                "History: keeping {} blocks (requested {}, minimum {} at height {}); oldest kept "
                "body at {}",
                history_window(m_nettype, m_history, cur_height),
                m_history,
                history_minimum(m_nettype, cur_height),
                cur_height,
                blockchain.db().history_start());

    r = mempool.init(max_txpool_weight);
    CHECK_AND_ASSERT_MES(r, false, "Failed to initialize memory pool");

    // now that we have a valid `blockchain`, we can clean out any
    // transactions in the pool that do not conform to the current fork
    mempool.validate(blockchain.get_network_version());

    bool show_time_stats = command_line::get_arg(vm, arg_show_time_stats) != 0;
    blockchain.set_show_time_stats(show_time_stats);

    block_sync_size = command_line::get_arg(vm, arg_block_sync_size);
    if (block_sync_size > BLOCKS_SYNCHRONIZING_MAX_COUNT)
        log::error(
                logcat,
                "Error --block-sync-size cannot be greater than {}",
                BLOCKS_SYNCHRONIZING_MAX_COUNT);

    // Loading json checkpoints writes them into the chain DB. A shared per-host chain reader opens
    // the DB read-only and leaves checkpoints to the writer, which owns them in the shared chain.
    if (!blockchain.db().is_read_only()) {
        log::info(globallogcat, "Loading checkpoints");
        CHECK_AND_ASSERT_MES(
                update_checkpoints_from_json_file(),
                false,
                "One or more checkpoints loaded from json conflicted with existing checkpoints.");
    }

    r = miner.init(vm, m_nettype);
    CHECK_AND_ASSERT_MES(r, false, "Failed to initialize miner instance");

    if (!keep_alt_blocks && !blockchain.db().is_read_only())
        blockchain.db().drop_alt_blocks();

    if (prune_blockchain) {
        // display a message if the blockchain is not pruned yet
        if (!blockchain.get_blockchain_pruning_seed()) {
            log::info(globallogcat, "Pruning blockchain...");
            CHECK_AND_ASSERT_MES(
                    blockchain.prune_blockchain(), false, "Failed to prune blockchain");
        } else {
            CHECK_AND_ASSERT_MES(
                    blockchain.update_blockchain_pruning(),
                    false,
                    "Failed to update blockchain pruning");
        }
    }

    return true;
}

std::unique_ptr<BlockchainDB> core::init_blockchain_db(
        fs::path folder, const boost::program_options::variables_map& vm) {

    std::string db_sync_mode = command_line::get_arg(vm, cryptonote::arg_db_sync_mode);
    bool fast_sync = command_line::get_arg(vm, arg_fast_block_sync) != 0;
    uint64_t blocks_threads = command_line::get_arg(vm, arg_prep_blocks_threads);
    bool db_salvage = command_line::get_arg(vm, cryptonote::arg_db_salvage) != 0;
    bool db_readonly = command_line::get_arg(vm, cryptonote::arg_db_readonly) != 0;
    // A shared per-host chain promotion re-exec opens the chain read-write even if --db-readonly
    // still lingers (for example from a config file); the inherited lock fd marks it as the writer.
    if (m_shared_chain_writer && command_line::get_arg(vm, arg_shared_chain_lock_fd) >= 0)
        db_readonly = false;

    // make sure the data directory exists, and try to lock it
    if (std::error_code ec;
        !fs::is_directory(folder, ec) && !fs::create_directories(folder, ec) && ec) {
        log::error(logcat, "Failed to create directory {}: {}", folder, ec.message());
        return nullptr;
    }

    auto db = new_db();
    if (!db) {
        log::error(logcat, "Failed to initialize a database");
        return nullptr;
    }

    folder /= db->get_db_name();
    log::info(globallogcat, "Loading blockchain from folder {} ...", folder);

    if (m_nettype == network_type::FAKECHAIN && !command_line::get_arg(vm, arg_keep_fakechain)) {
        // reset the db by removing the database file before opening it
        if (!db->remove_data_file(folder)) {
            log::error(logcat, "Failed to remove data file in {}", folder);
            return nullptr;
        }
    }

    // default to fast:async:1 if overridden
    blockchain_db_sync_mode sync_mode = db_defaultsync;
    bool sync_on_blocks = true;
    uint64_t sync_threshold = 1;

    try {
        uint64_t db_flags = 0;

        std::vector<std::string> options;
        boost::trim(db_sync_mode);
        boost::split(options, db_sync_mode, boost::is_any_of(" :"));
        const bool db_sync_mode_is_default =
                command_line::is_arg_defaulted(vm, cryptonote::arg_db_sync_mode);

        for (const auto& option : options)
            log::debug(logcat, "option: {}", option);

        // default to fast:async:1
        uint64_t DEFAULT_FLAGS = DBF_FAST;

        if (options.size() == 0) {
            // default to fast:async:1
            db_flags = DEFAULT_FLAGS;
        }

        bool safemode = false;
        if (options.size() >= 1) {
            if (options[0] == "safe") {
                safemode = true;
                db_flags = DBF_SAFE;
                sync_mode = db_sync_mode_is_default ? db_defaultsync : db_nosync;
            } else if (options[0] == "fast") {
                db_flags = DBF_FAST;
                sync_mode = db_sync_mode_is_default ? db_defaultsync : db_async;
            } else if (options[0] == "fastest") {
                db_flags = DBF_FASTEST;
                sync_threshold = 1000;  // default to fastest:async:1000
                sync_mode = db_sync_mode_is_default ? db_defaultsync : db_async;
            } else
                db_flags = DEFAULT_FLAGS;
        }

        if (options.size() >= 2 && !safemode) {
            if (options[1] == "sync")
                sync_mode = db_sync_mode_is_default ? db_defaultsync : db_sync;
            else if (options[1] == "async")
                sync_mode = db_sync_mode_is_default ? db_defaultsync : db_async;
        }

        if (options.size() >= 3 && !safemode) {
            char* endptr;
            uint64_t threshold = strtoull(options[2].c_str(), &endptr, 0);
            if (*endptr == '\0' || !strcmp(endptr, "blocks")) {
                sync_on_blocks = true;
                sync_threshold = threshold;
            } else if (!strcmp(endptr, "bytes")) {
                sync_on_blocks = false;
                sync_threshold = threshold;
            } else {
                log::error(logcat, "Invalid db sync mode: {}", options[2]);
                return nullptr;
            }
        }

        if (db_salvage)
            db_flags |= DBF_SALVAGE;

        if (db_readonly) {
            // Shared per-host chain reader: open the environment read-only (LMDB maps this to
            // MDB_RDONLY). One writer daemon maintains the chain; readers never write it.
            db_flags |= DBF_RDONLY;
            log::info(
                    globallogcat,
                    "Opening the blockchain database READ-ONLY (shared per-host chain reader)");
        }

        db->open(folder, m_nettype, db_flags);
        if (!db->m_open)
            return nullptr;
    } catch (const DB_ERROR& e) {
        log::error(logcat, "Error opening database: {}", e.what());
        return nullptr;
    }

    blockchain.set_user_options(
            blocks_threads, sync_on_blocks, sync_threshold, sync_mode, fast_sync);

    return db;
}

// Process argv captured at startup, used only to rebuild the command line for a shared per-host
// chain promotion re-exec (try_promote -> reexec_as_writer). A function-local static sidesteps any
// static-initialisation-order concern; it is written once from main() before init.
static std::vector<std::string>& saved_process_argv() {
    static std::vector<std::string> argv;
    return argv;
}

void core::set_process_argv(int argc, char const* const* argv) {
    auto& store = saved_process_argv();
    store.clear();
    store.reserve(argc > 0 ? static_cast<size_t>(argc) : 0);
    for (int i = 0; i < argc; i++)
        store.emplace_back(argv[i] ? argv[i] : "");
}

bool core::reclaim_writer_lock_from_promoted(
        const fs::path& chain_folder, const fs::path& lock_path) {
#ifdef _WIN32
    (void)chain_folder;
    (void)lock_path;
    return false;
#else
    if (m_shared_chain_reclaim_timeout.count() <= 0)
        return false;  // reclaim disabled: fail as before

    // The fresh acquire just failed, so this process does NOT hold the lock; reading the holder's
    // lease here is safe (it would not be if we held the lock -- see the fcntl note in the lock).
    auto lease = shared_chain::writer_lock::read(lock_path);
    if (!lease || lease->role != shared_chain::WRITER_ROLE_PROMOTED)
        // Held by another designated writer, or an unknown/old-format holder: do not reclaim.
        return false;

    log::warning(
            globallogcat,
            "Shared per-host chain: writer lock held by a PROMOTED failover writer (pid {}); this "
            "designated writer is requesting a handoff for up to {}s instead of failing to start.",
            lease->pid,
            m_shared_chain_reclaim_timeout.count());

    const auto deadline = std::chrono::steady_clock::now() + m_shared_chain_reclaim_timeout;
    bool acquired = false;
    while (std::chrono::steady_clock::now() < deadline) {
        // Refresh the request so the promoted writer (and any promotable reader) keep honouring it,
        // then retry the acquire. The 100 ms poll beats the promoted writer's ~1 s step-down check
        // and the readers' 3 s promote poll, so the freed lock comes to us.
        shared_chain::write_reclaim_request(chain_folder, static_cast<int64_t>(::getpid()));
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        if (m_writer_lock->try_acquire()) {
            acquired = true;
            break;
        }
    }
    shared_chain::clear_reclaim_request(chain_folder);

    if (acquired)
        log::warning(
                globallogcat,
                "Shared per-host chain: reclaimed the writer lock from the promoted writer; taking "
                "over as the designated writer ({}).",
                lock_path);
    else
        log::error(
                globallogcat,
                "Shared per-host chain: the promoted writer did not step down within {}s; not taking "
                "the lock ({}).",
                m_shared_chain_reclaim_timeout.count(),
                lock_path);
    return acquired;
#endif
}

bool core::writer_sn_state_self_audit() {
    if (!m_shared_chain_writer)
        return true;
    const auto chain_dir = m_writer_lock_path.parent_path();

    // A diverged reader on this host drops a marker naming the height at which ITS derived Pulse
    // quorum disagreed with the committed block. Re-run the same check from the WRITER's own state:
    // this is the only place that can tell shared-blob poison (Branch A) from a reader-local load
    // divergence (Branch B).
    if (auto marker = shared_chain::read_diverged_marker(chain_dir)) {
        const uint64_t H = marker->height;
        // Stale-marker guard (heal/reload race). The reader stamps the marker with the SN-state
        // epoch it had loaded when it diverged. If that is older than the writer's current epoch,
        // the writer has already healed past it and the reader simply has not polled the bumped
        // epoch yet (its epoch poll is throttled, but its re-drop is not, so a still-latched reader
        // can re-drop a marker carrying the pre-heal epoch before it reloads). Such a marker is
        // stale by construction: the reader reloads the clean blob on its next poll and the
        // divergence clears with no writer action. Consume it quietly and do NOT classify it as
        // Branch A/B, which would mistake an already-healed reader for a poisoned blob or a
        // deterministic serialise bug and recommend a disruptive P0 rebuild. A genuine persistent
        // divergence re-drops a marker stamped with the CURRENT epoch (reader reloaded, then
        // re-latched on the next tip block), which is not stale and falls through to self-verify.
        if (marker->reader_epoch < m_sn_state_epoch) {
            log::debug(
                    globallogcat,
                    "Shared per-host chain: ignoring a stale diverged-marker at height {} (reader "
                    "epoch {} < writer epoch {}); the reader diverged before the last heal and has "
                    "not yet reloaded. Consuming it, no action needed.",
                    H,
                    marker->reader_epoch,
                    m_sn_state_epoch);
            shared_chain::clear_diverged_marker(chain_dir);
            return true;
        }
        const bool writer_ok = service_node_list.writer_self_verify_height(H);
        if (!writer_ok) {
            // Branch A: the writer's own derived quorum also fails to verify the committed block, so
            // the persisted shared blob is poisoned. P1 does not rebuild (that is P0/P2); surface it
            // loudly and do NOT bump the epoch (a reload would only reload the same poison).
            log::critical(
                    globallogcat,
                    "Shared per-host chain WRITER SN-state also diverges at height {}: the persisted "
                    "shared blob is poisoned (Branch A). Auto-heal P1 does not rebuild; run the P0 "
                    "rebuild (sharedchain-autoheal-p0.sh). NOT bumping the SN-state epoch.",
                    H);
            shared_chain::clear_diverged_marker(chain_dir);  // consume; a fresh divergence re-drops it
            return true;
        }
        // Branch B: the writer's live state is consensus-correct at H, so only the reader's loaded
        // blob was wrong (a serialize/deserialize round-trip divergence). Re-serialise a fresh blob
        // from the known-good live state and bump the epoch so diverged readers reload it.
        // Rate-limit the heal. A real Branch B (transient load/deserialise divergence on one reader)
        // heals once and the reloaded blob verifies, so this throttle never bites it. But if the
        // re-serialised blob ITSELF still diverges on reload, the reader re-latches, re-marks, and we
        // would re-heal every self-verify tick forever. A heal that re-triggers inside the window is
        // therefore the design-section-8 signature of a deterministic serialise/deserialise bug, not
        // transient corruption; log it loudly and stop re-serialising (a reload cannot fix it anyway).
        using namespace std::chrono_literals;
        static constexpr auto SN_BRANCH_B_MIN_HEAL_INTERVAL = 5min;
        const auto now = std::chrono::steady_clock::now();
        if (m_last_branch_b_heal.time_since_epoch().count() != 0 &&
            now - m_last_branch_b_heal < SN_BRANCH_B_MIN_HEAL_INTERVAL) {
            log::critical(
                    globallogcat,
                    "Shared per-host chain auto-heal Branch B re-triggered at height {} within {}s of "
                    "the previous heal: the re-serialised SN-state blob still diverges on reader "
                    "reload. That is a deterministic SN-state serialise/deserialise bug (design "
                    "section 8), not transient load corruption, and re-serialising again cannot fix "
                    "it. NOT re-serialising (would loop); run the P0 rebuild and investigate.",
                    H,
                    std::chrono::duration_cast<std::chrono::seconds>(SN_BRANCH_B_MIN_HEAL_INTERVAL)
                            .count());
            shared_chain::clear_diverged_marker(chain_dir);
            return true;
        }
        service_node_list.store();
        ++m_sn_state_epoch;
        shared_chain::write_sn_state_epoch(chain_dir, m_sn_state_epoch);
        m_last_branch_b_heal = now;
        log::warning(
                globallogcat,
                "Shared per-host chain auto-heal Branch B: writer SN-state verifies at height {}; "
                "re-serialised a fresh SN-state blob and bumped the SN-state epoch to {} so diverged "
                "readers on this host reload the clean blob.",
                H,
                m_sn_state_epoch);
        shared_chain::clear_diverged_marker(chain_dir);
        return true;
    }

    // No marker: a bounded periodic self-audit of the most recent committed Pulse block, to catch
    // Branch A poison before any reader stumbles onto it. One block only, so it never blocks the idle
    // loop long enough to stall the lease heartbeat (which would self-fence the writer).
    const uint64_t h = blockchain.get_current_blockchain_height();
    if (h >= 2) {
        const uint64_t tip = h - 1;
        if (!service_node_list.writer_self_verify_height(tip))
            log::critical(
                    globallogcat,
                    "Shared per-host chain WRITER SN-state self-audit FAILED at tip height {}: the "
                    "writer's own derived Pulse quorum does not verify the committed block. The "
                    "persisted shared blob is poisoned (Branch A); run the P0 rebuild. (No reader "
                    "marker yet.)",
                    tip);
    }
    return true;
}

bool core::try_promote() {
#ifdef _WIN32
    return true;  // the shared per-host chain is a Linux-fleet feature
#else
    // A reader whose locally-derived Pulse quorum has diverged from on-chain consensus (poisoned
    // SN-state blob) must never become the writer: promoting would persist its diverged SN-state as
    // the host-authoritative blob and poison every other reader on the host via the normal
    // reader-load path. Stay a read-only reader and keep the divergence loud in the logs until the
    // SN-state is rebuilt clean from the chain.
    if (service_node_list.sn_state_diverged()) {
        log::warning(
                globallogcat,
                "Shared per-host chain: NOT promoting to writer because this reader's SN-state has "
                "diverged from consensus (first detected at height {}); a diverged reader must not "
                "become the writer.",
                service_node_list.sn_state_diverged_height());
        return true;
    }
    // Do not steal the lock while a returning designated writer is reclaiming leadership from a
    // promoted writer: the freed lock must go to the designated writer, not to another reader
    // promoting. The request goes stale within seconds if that writer dies mid-handoff, so normal
    // failover resumes on its own.
    if (auto req = shared_chain::read_reclaim_request(m_writer_lock_path.parent_path());
        req && shared_chain::reclaim_request_live(*req))
        return true;

    if (!m_promote_lock)
        m_promote_lock = std::make_unique<shared_chain::writer_lock>(
                m_writer_lock_path, shared_chain::WRITER_ROLE_PROMOTED);

    if (!m_promote_lock->try_acquire())
        return true;  // a live writer still holds the lock; stay a reader (no preemption)

    // The lock was free and is now held by this reader: the writer is gone. Promote by re-execing
    // into writer mode, carrying the still-held, non-close-on-exec lock fd across the execv so
    // leadership is continuous with no window for a second acquirer.
    const int lock_fd = m_promote_lock->fd();
    log::warning(
            globallogcat,
            "Shared per-host chain: writer lock is free and now held by this reader; promoting to "
            "writer via re-exec (lock fd {})",
            lock_fd);
    reexec_as_writer(lock_fd);  // does not return on success

    // Only here if the re-exec failed (could not resolve the binary or execv errored). We hold the
    // lock but cannot become the writer. Release it so another daemon can take over, and stop
    // trying to promote so we do not hot-loop re-acquiring the lock every poll; we keep running as
    // a correct read-only reader.
    log::error(
            globallogcat,
            "Shared per-host chain promotion re-exec failed; releasing the writer lock and "
            "continuing as a read-only reader");
    m_promote_lock->release();
    m_shared_chain_promote = false;
    return true;
#endif
}

void core::reexec_as_writer(int lock_fd) {
#ifndef _WIN32
    // Make sure the lock fd survives the execv (it is opened without O_CLOEXEC; clear the flag
    // defensively in case that ever changes).
    if (int flags = ::fcntl(lock_fd, F_GETFD); flags != -1)
        ::fcntl(lock_fd, F_SETFD, flags & ~FD_CLOEXEC);

    const auto& saved = saved_process_argv();
    if (saved.empty()) {
        log::error(
                globallogcat,
                "Shared per-host chain promotion: no saved argv (set_process_argv was not called); "
                "cannot re-exec safely");
        return;
    }

    // Resolve our own binary: prefer the real running image via /proc/self/exe, fall back to
    // argv[0].
    std::string exe;
    {
        char buf[4096];
        ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            exe = buf;
        }
    }
    if (exe.empty())
        exe = saved[0];

    // Rebuild the command line: drop the reader-only options and add the writer ones plus the
    // inherited lock fd. Skip --db-readonly, --shared-chain-promote, --shared-chain-promote-grace
    // (and its separate value token), and any prior --shared-chain-lock-fd (and its value).
    std::vector<std::string> args;
    args.reserve(saved.size() + 2);
    args.push_back(saved[0]);
    for (size_t i = 1; i < saved.size(); i++) {
        const std::string& a = saved[i];
        if (a == "--db-readonly" || a == "--shared-chain-promote")
            continue;
        if (a == "--shared-chain-promote-grace" || a == "--shared-chain-lock-fd") {
            i++;  // also skip the following value token
            continue;
        }
        if (a.rfind("--shared-chain-promote-grace=", 0) == 0 ||
            a.rfind("--shared-chain-lock-fd=", 0) == 0)
            continue;
        args.push_back(a);
    }
    args.push_back("--shared-chain-writer");
    args.push_back("--shared-chain-lock-fd=" + std::to_string(lock_fd));

    log::warning(
            globallogcat, "Shared per-host chain: re-execing {} as the shared-chain writer", exe);
    oxen::log::flush();

    std::vector<char*> cargv;
    cargv.reserve(args.size() + 1);
    for (auto& s : args)
        cargv.push_back(const_cast<char*>(s.c_str()));
    cargv.push_back(nullptr);

    // Mark every inherited file descriptor close-on-exec except the writer-lock fd (which the new
    // writer adopts) and std{in,out,err}. The p2p, RPC, quorumnet and OxenMQ listening sockets are
    // not created with SOCK_CLOEXEC, so without this they survive the execv and keep their ports
    // bound; the re-exec'd writer then fails to bind its own ports ("Failed to bind IPv4") and
    // exits, which frees the lock and makes the next reader promote and crash too, cascading the
    // whole shared group down from a single writer stop. Marking them close-on-exec frees the ports
    // for the new image. The lock fd is deliberately kept (its CLOEXEC is cleared above) and stdio
    // is kept so logging to the redirected log file survives the exec.
    if (DIR* d = ::opendir("/proc/self/fd")) {
        const int dir_fd = ::dirfd(d);
        for (struct dirent* e; (e = ::readdir(d)) != nullptr;) {
            char* end = nullptr;
            long fd = ::strtol(e->d_name, &end, 10);
            if (end == e->d_name || *end != '\0')
                continue;  // "." and ".."
            if (fd <= 2 || fd == lock_fd || fd == dir_fd)
                continue;
            if (int flags = ::fcntl(static_cast<int>(fd), F_GETFD); flags != -1)
                ::fcntl(static_cast<int>(fd), F_SETFD, flags | FD_CLOEXEC);
        }
        ::closedir(d);
    }

    ::execv(exe.c_str(), cargv.data());
    // execv only returns on failure. After an in-place upgrade the resolved path is gone (it reads
    // back as "<path> (deleted)"); the running image is still reachable through /proc/self/exe.
    const int exec_errno = errno;
    ::execv("/proc/self/exe", cargv.data());
    log::error(
            globallogcat,
            "Shared per-host chain promotion execv({}) failed: {}",
            exe,
            std::strerror(exec_errno));
#else
    (void)lock_fd;
#endif
}

/// Loads a key from disk, if it exists, otherwise generates a new key pair and saves it to disk.
///
/// The existing key can be encoded as raw bytes; or hex (with or without a 0x prefix and/or \n
/// suffix).
///
/// get_pubkey - a function taking (privkey &, pubkey &) that sets the pubkey from the privkey;
///              returns true for success/false for failure
/// generate_pair - a void function taking (privkey &, pubkey &) that sets them to the generated
/// values; can throw on error.
///
/// Any extra arguments (passed in `extra...`) are appended to the get_pubkey or generate_pair
/// function calls.
template <
        typename Privkey,
        typename Pubkey,
        typename... Extra,
        std::invocable<const Privkey&, Pubkey&, Extra&...> GetPubkey,
        std::invocable<Privkey&, Pubkey&, Extra&...> GeneratePair>
bool init_key(
        const fs::path& keypath,
        Privkey& privkey,
        Pubkey& pubkey,
        GetPubkey get_pubkey,
        GeneratePair generate_pair,
        Extra&... extra) {
    std::error_code ec;
    if (fs::exists(keypath, ec)) {
        std::string keystr;
        bool r = tools::slurp_file(keypath, keystr);
        CHECK_AND_ASSERT_MES(r, false, "failed to load service node key from {}", keypath);

        OXEN_DEFER {
            memwipe(keystr.data(), keystr.size());
        };

        if (keystr.size() == sizeof(privkey))
            // raw bytes:
            memcpy(&unwrap(unwrap(privkey)), keystr.data(), sizeof(privkey));
        else {
            // Try to load as hex with a 0x prefix and optional \n suffix
            std::string_view keyv{keystr};
            if (keyv.starts_with("0x"))
                keyv.remove_prefix(2);
            if (keyv.ends_with('\n'))
                keyv.remove_suffix(1);
            if (keyv.size() == 2 * sizeof(privkey) && oxenc::is_hex(keyv))
                oxenc::from_hex(keyv.begin(), keyv.end(), privkey.data());
            else {
                log::error(logcat, "service node key file {} is invalid", keypath);
                return false;
            }
        }

        r = get_pubkey(privkey, pubkey, extra...);
        CHECK_AND_ASSERT_MES(r, false, "failed to generate pubkey from secret key");
    } else {
        try {
            generate_pair(privkey, pubkey, extra...);
        } catch (const std::exception& e) {
            log::error(logcat, "failed to generate keypair {}", e.what());
            return false;
        }

        std::string privkey_hex;
        OXEN_DEFER {
            memwipe(privkey_hex.data(), privkey_hex.size());
        };
        privkey_hex.reserve(2 * sizeof(privkey) + 3);
        privkey_hex += "0x";
        auto guts = tools::view_guts(privkey);
        oxenc::to_hex(guts.begin(), guts.end(), std::back_inserter(privkey_hex));
        privkey_hex += '\n';
        bool r = tools::dump_file(keypath, privkey_hex);
        CHECK_AND_ASSERT_MES(r, false, "failed to save service node key to {}", keypath);

        fs::permissions(keypath, fs::perms::owner_read, ec);
    }
    return true;
}

//-----------------------------------------------------------------------------------------------
bool core::init_service_keys() {
    auto& keys = m_service_keys;

    static_assert(
            sizeof(crypto::ed25519_public_key) == crypto_sign_ed25519_PUBLICKEYBYTES &&
                    sizeof(crypto::ed25519_secret_key) == crypto_sign_ed25519_SECRETKEYBYTES &&
                    sizeof(crypto::ed25519_signature) == crypto_sign_BYTES &&
                    sizeof(crypto::x25519_public_key) == crypto_scalarmult_curve25519_BYTES &&
                    sizeof(crypto::x25519_secret_key) == crypto_scalarmult_curve25519_BYTES,
            "Invalid ed25519/x25519 sizes");

    // <data>/key_ed25519: Standard ed25519 secret key.  We always have this, and generate one if it
    // doesn't exist.
    if (!init_key(
                m_config_folder / "key_ed25519",
                keys.key_ed25519,
                keys.pub_ed25519,
                [](const crypto::ed25519_secret_key& sk, crypto::ed25519_public_key& pk) {
                    crypto_sign_ed25519_sk_to_pk(pk.data(), sk.data());
                    return true;
                },
                [](crypto::ed25519_secret_key& sk, crypto::ed25519_public_key& pk) {
                    crypto_sign_ed25519_keypair(pk.data(), sk.data());
                }))
        return false;

    // Standard x25519 keys generated from the ed25519 keypair, used for encrypted communication
    // between SNs
    int rc = crypto_sign_ed25519_pk_to_curve25519(keys.pub_x25519.data(), keys.pub_ed25519.data());
    CHECK_AND_ASSERT_MES(rc == 0, false, "failed to convert ed25519 pubkey to x25519");
    crypto_sign_ed25519_sk_to_curve25519(keys.key_x25519.data(), keys.key_ed25519.data());

    // BLS pubkey, used by service nodes when interacting with the Ethereum smart contract
    if (m_service_node && !init_key(
                                  m_config_folder / "key_bls",
                                  keys.key_bls,
                                  keys.pub_bls,
                                  [](const auto& sk, auto& pk) {
                                      // Load from existing
                                      pk = get_pubkey(sk);
                                      return true;
                                  },
                                  [](eth::bls_secret_key& sk, eth::bls_public_key& pk) {
                                      // Generate new one
                                      sk = eth::generate_bls_key();
                                      pk = get_pubkey(sk);
                                  }))
        return false;

    // Our primary SN pubkey used to be different from our Ed25519 key, and lived in its own `key`
    // file, and up until HF21 we communicated the Ed25519 key via uptime proofs, which could be
    // different.  Starting in HF21 (and Oxen 11.3) we rewrote all SN entries to use the Ed25519 key
    // as the pubkey, forcing unification, and so now completely ignore the `key` file, always
    // deriving it from the Ed25519 key.  Unlike key_ed25519 which does get used for other purposes,
    // this primary key was only used for service nodes and so has no effect on non-service nodes,
    // so we don't set it unless running in service node mode.
    //
    // The reason for this mess is that Monero didn't implement Ed25519 properly, and saved the
    // private scalar instead of the seed, from which you cannot go back to the seed to do proper
    // Ed25519, and so rather than fix that mistake Monero also implemented their own non-standard
    // signatures using Ed25519 cryptography, negating one of EdDSA's fundmental properties of not
    // relying on randomness for signature generation.  Yay Monero!
    if (m_service_node) {
        keys.key = crypto::ed25519_to_monero_secret_key(keys.key_ed25519);
        if (!crypto::secret_key_to_public_key(keys.key, keys.pub))
            throw oxen::traced<std::runtime_error>{"Failed to derive primary key from ed25519 key"};
        if (std::memcmp(keys.pub.data(), keys.pub_ed25519.data(), 32))
            throw oxen::traced<std::runtime_error>{
                    "Internal error: unexpected primary pubkey and ed25519 pubkey mismatch"};
    } else {
        keys.key.zero();
        keys.pub.zero();
        keys.key_bls.zero();
        keys.pub_bls.zero();
    }

    auto style = fg(fmt::terminal_color::yellow) | fmt::emphasis::bold;
    log::info(
            globallogcat,
            fg(fmt::terminal_color::cyan) | fmt::emphasis::bold,
            "{} public keys:",
            m_service_node ? "Service node" : "Node");
    log::info(
            globallogcat,
            style,
            "- {}ed25519: {:x}",
            m_service_node ? "primary/" : "",
            keys.pub_ed25519);
    log::info(globallogcat, style, "- x25519: {:x}", keys.pub_x25519);
    // .snode address is the ed25519 pubkey, encoded with base32z and with .snode appended:
    if (m_service_node) {
        log::info(globallogcat, style, "- bls: {:x}", keys.pub_bls);
        log::info(globallogcat, style, "- lokinet: {:a}.snode", keys.pub_ed25519);
    }

    return true;
}

oxenmq::AuthLevel core::omq_check_access(const crypto::x25519_public_key& pubkey) const {
    auto it = m_omq_auth.find(pubkey);
    if (it != m_omq_auth.end())
        return it->second;
    return oxenmq::AuthLevel::denied;
}

// Builds an allow function; takes `*this`, the default auth level, and whether this connection
// should allow incoming SN connections.
//
// default_auth should be AuthLevel::denied if only pre-approved connections may connect,
// AuthLevel::basic for public RPC, AuthLevel::admin for a (presumably localhost) unrestricted
// port, and AuthLevel::none for a super restricted mode (generally this is useful when there are
// also SN-restrictions on commands, i.e. for quorumnet).
//
// check_sn is whether we check an incoming key against known service nodes (and thus return
// "true" for the service node access if it checks out).
//
oxenmq::AuthLevel core::omq_allow(
        std::string_view ip, std::string_view x25519_pubkey_str, oxenmq::AuthLevel default_auth) {
    using namespace oxenmq;
    AuthLevel auth = default_auth;
    if (x25519_pubkey_str.size() == sizeof(crypto::x25519_public_key)) {
        auto x25519_pubkey = tools::make_from_guts<crypto::x25519_public_key>(x25519_pubkey_str);
        auto user_auth = omq_check_access(x25519_pubkey);
        if (user_auth >= AuthLevel::basic) {
            if (user_auth > auth)
                auth = user_auth;
            log::info(
                    log::Cat("omq"),
                    "Incoming {}-authenticated connection",
                    oxenmq::to_string(auth));
        }

        log::debug(
                log::Cat("omq"),
                "Incoming [{}] curve connection from {}/{}",
                to_string(auth),
                ip,
                x25519_pubkey);
    } else {
        log::info(log::Cat("omq"), "Incoming [{}] plain connection from {}", to_string(auth), ip);
    }
    return auth;
}

void core::init_oxenmq(const boost::program_options::variables_map& vm) {
    using namespace oxenmq;
    m_omq = std::make_shared<OxenMQ>(
            tools::copy_guts(m_service_keys.pub_x25519),
            tools::copy_guts(m_service_keys.key_x25519),
            m_service_node,
            [this](std::string_view x25519_pk) {
                return service_node_list.remote_lookup(x25519_pk);
            });

    // ping.ping: a simple debugging target for pinging the omq listener
    m_omq->add_category("ping", Access{AuthLevel::none})
            .add_request_command("ping", [](Message& m) {
                log::info(log::Cat("omq"), "Received ping from {}", m.conn.to_string());
                m.send_reply("pong");
            });

    if (m_service_node) {

        // Service nodes always listen for quorumnet data on the p2p IP, quorumnet port
        std::string listen_ip = vm["p2p-bind-ip"].as<std::string>();
        if (listen_ip.empty())
            listen_ip = "0.0.0.0";
        std::string qnet_listen = "tcp://{}:{}"_format(listen_ip, m_quorumnet_port);
        log::info(globallogcat, "OxenMQ/quorumnet listening on {} (quorumnet)", qnet_listen);
        m_omq->listen_curve(
                qnet_listen,
                [this, public_ = command_line::get_arg(vm, arg_omq_quorumnet_public)](
                        std::string_view ip, std::string_view pk, bool) {
                    return omq_allow(ip, pk, public_ ? AuthLevel::basic : AuthLevel::none);
                });

        m_pulse = pulse::pulse{*this};
        m_quorumnet_state = quorumnet_new(*this, m_pulse);
    }

    quorumnet_init(*this, m_quorumnet_state);
}

void core::start_oxenmq() {
    update_omq_sns();  // Ensure we have SNs set for the current block before starting

    if (m_service_node) {
        m_pulse_thread_id = m_omq->add_tagged_thread("pulse");
        m_pulse.init(m_quorumnet_state);
        m_omq->add_timer(m_pulse, 500ms, false, m_pulse_thread_id);
        m_omq->add_timer([this]() { check_service_node_time(); }, 5s, false);
        m_omq->add_timer([this]() { check_service_node_ip_address(); }, 15min, false);
    }
    // Pulse-recovery: authorized fallback nodes emit the signed (PoW-free) fallback block when Pulse
    // stalls. Registered only when a fallback miner key is loaded; inert before rev1 activates.
    if (m_fallback_miner_key != crypto::null<crypto::secret_key>)
        m_omq->add_timer([this]() { try_produce_fallback_block(); }, 1s, false);
    // Reclaim idle RandomX verification caches (~256 MB each) after sustained inactivity so
    // verify-only service nodes do not hold them when no PoW blocks are being verified.
    m_omq->add_timer([]() { rx_release_idle_cache(600); }, 1min, false);
    m_omq->start();

    // This forces an IP check after initialization instead of deferring it 15 minutes.
    check_service_node_ip_address();
}

//-----------------------------------------------------------------------------------------------
void core::deinit() {
#ifdef ENABLE_SYSTEMD
    sd_notify(0, "STOPPING=1\nSTATUS=Shutting down");
#endif
    // Stop the self-fence watchdog first: a clean shutdown may take longer than the fence timeout
    // (it flushes state), and we must not let the watchdog fence a deliberate shutdown.
    if (m_fence_watchdog)
        m_fence_watchdog->stop();
    if (m_quorumnet_state)
        quorumnet_delete(m_quorumnet_state);
    m_omq.reset();
    service_node_list.store();
    miner.stop();
    mempool.deinit();
    blockchain.deinit();
    // Release the writer lock last, after the final writes are flushed and the chain is closed, so a
    // reader only promotes once this writer is truly done writing.
    if (m_writer_lock)
        m_writer_lock->release();
}
//-----------------------------------------------------------------------------------------------
void core::test_drop_download() {
    m_test_drop_download = false;
}
//-----------------------------------------------------------------------------------------------
void core::test_drop_download_height(uint64_t height) {
    m_test_drop_download_height = height;
}
//-----------------------------------------------------------------------------------------------
bool core::get_test_drop_download() const {
    return m_test_drop_download;
}
//-----------------------------------------------------------------------------------------------
bool core::get_test_drop_download_height() const {
    if (m_test_drop_download_height == 0)
        return true;

    if (blockchain.get_current_blockchain_height() <= m_test_drop_download_height)
        return true;

    return false;
}
//-----------------------------------------------------------------------------------------------
void core::parse_incoming_tx_pre(tx_verification_batch_info& tx_info) {
    if (tx_info.blob->size() > MAX_TX_SIZE) {
        log::info(
                logcat, "WRONG TRANSACTION BLOB, too big size {}, rejected", tx_info.blob->size());
        tx_info.tvc.m_verifivation_failed = true;
        tx_info.tvc.m_too_big = true;
        return;
    } else if (tx_info.blob->empty()) {
        log::info(logcat, "WRONG TRANSACTION BLOB, blob is empty, rejected");
        tx_info.tvc.m_verifivation_failed = true;
        return;
    }

    tx_info.parsed = parse_and_validate_tx_from_blob(*tx_info.blob, tx_info.tx, tx_info.tx_hash);
    if (!tx_info.parsed) {
        log::info(logcat, "WRONG TRANSACTION BLOB, Failed to parse, rejected");
        tx_info.tvc.m_verifivation_failed = true;
        return;
    }
    // std::cout << "!"<< tx.vin.size() << std::endl;

    std::lock_guard lock{bad_semantics_txes_lock};
    for (int idx = 0; idx < 2; ++idx) {
        if (bad_semantics_txes[idx].find(tx_info.tx_hash) != bad_semantics_txes[idx].end()) {
            log::info(logcat, "Transaction already seen with bad semantics, rejected");
            tx_info.tvc.m_verifivation_failed = true;
            return;
        }
    }
    tx_info.result = true;
}
//-----------------------------------------------------------------------------------------------
void core::set_semantics_failed(const crypto::hash& tx_hash) {
    log::info(logcat, "WRONG TRANSACTION BLOB, Failed to check tx {} semantic, rejected", tx_hash);
    bad_semantics_txes_lock.lock();
    bad_semantics_txes[0].insert(tx_hash);
    if (bad_semantics_txes[0].size() >= BAD_SEMANTICS_TXES_MAX_SIZE) {
        std::swap(bad_semantics_txes[0], bad_semantics_txes[1]);
        bad_semantics_txes[0].clear();
    }
    bad_semantics_txes_lock.unlock();
}
//-----------------------------------------------------------------------------------------------
static bool is_canonical_bulletproof_layout(const std::vector<rct::Bulletproof>& proofs) {
    if (proofs.size() != 1)
        return false;
    const size_t sz = proofs[0].V.size();
    if (sz == 0 || sz > TX_BULLETPROOF_MAX_OUTPUTS)
        return false;
    return true;
}
//-----------------------------------------------------------------------------------------------
void core::parse_incoming_tx_accumulated_batch(
        std::vector<tx_verification_batch_info>& tx_info, bool kept_by_block) {
    // Always check semantics: the embedded hash area is keyed on our height, not the tx's block.
    std::vector<const rct::rctSig*> rvv;
    for (size_t n = 0; n < tx_info.size(); ++n) {
        if (!tx_info[n].result || tx_info[n].already_have)
            continue;

        if (!check_tx_semantic(tx_info[n].tx, kept_by_block)) {
            set_semantics_failed(tx_info[n].tx_hash);
            tx_info[n].tvc.m_verifivation_failed = true;
            tx_info[n].result = false;
            continue;
        }

        if (!tx_info[n].tx.is_transfer())
            continue;
        const rct::rctSig& rv = tx_info[n].tx.rct_signatures;
        switch (rv.type) {
            case rct::RCTType::Null:
                // coinbase should not come here, so we reject for all other types
                log::error(log::Cat("verify"), "Unexpected Null rctSig type");
                set_semantics_failed(tx_info[n].tx_hash);
                tx_info[n].tvc.m_verifivation_failed = true;
                tx_info[n].result = false;
                break;
            case rct::RCTType::Simple:
                if (!rct::verRctSemanticsSimple(rv)) {
                    log::error(log::Cat("verify"), "rct signature semantics check failed");
                    set_semantics_failed(tx_info[n].tx_hash);
                    tx_info[n].tvc.m_verifivation_failed = true;
                    tx_info[n].result = false;
                    break;
                }
                break;
            case rct::RCTType::Full:
                if (!rct::verRct(rv, true)) {
                    log::error(log::Cat("verify"), "rct signature semantics check failed");
                    set_semantics_failed(tx_info[n].tx_hash);
                    tx_info[n].tvc.m_verifivation_failed = true;
                    tx_info[n].result = false;
                    break;
                }
                break;
            case rct::RCTType::Bulletproof:
            case rct::RCTType::Bulletproof2:
            case rct::RCTType::CLSAG:
                if (!is_canonical_bulletproof_layout(rv.p.bulletproofs)) {
                    log::error(log::Cat("verify"), "Bulletproof does not have canonical form");
                    set_semantics_failed(tx_info[n].tx_hash);
                    tx_info[n].tvc.m_verifivation_failed = true;
                    tx_info[n].result = false;
                    break;
                }
                rvv.push_back(&rv);  // delayed batch verification
                break;
            default:
                log::error(log::Cat("verify"), "Unknown rct type: {}", (int)rv.type);
                set_semantics_failed(tx_info[n].tx_hash);
                tx_info[n].tvc.m_verifivation_failed = true;
                tx_info[n].result = false;
                break;
        }
    }
    if (!rvv.empty() && !rct::verRctSemanticsSimple(rvv)) {
        log::info(
                logcat,
                "One transaction among this group has bad semantics, verifying one at a time");
        const bool assumed_bad = rvv.size() == 1;  // if there's only one tx, it must be the bad one
        for (size_t n = 0; n < tx_info.size(); ++n) {
            if (!tx_info[n].result || tx_info[n].already_have)
                continue;
            if (!rct::is_rct_bulletproof(tx_info[n].tx.rct_signatures.type))
                continue;
            if (assumed_bad || !rct::verRctSemanticsSimple(tx_info[n].tx.rct_signatures)) {
                set_semantics_failed(tx_info[n].tx_hash);
                tx_info[n].tvc.m_verifivation_failed = true;
                tx_info[n].result = false;
            }
        }
    }
}
//-----------------------------------------------------------------------------------------------
std::vector<cryptonote::tx_verification_batch_info> core::parse_incoming_txs(
        const std::vector<std::string>& tx_blobs, const tx_pool_options& opts) {
    // Caller needs to do this around both this *and* handle_parsed_txs
    // auto lock = incoming_tx_lock();
    std::vector<cryptonote::tx_verification_batch_info> tx_info(tx_blobs.size());

    tools::threadpool& tpool = tools::threadpool::getInstance();
    tools::threadpool::waiter waiter;
    for (size_t i = 0; i < tx_blobs.size(); i++) {
        tx_info[i].blob = &tx_blobs[i];
        tpool.submit(&waiter, [this, &info = tx_info[i]] {
            try {
                parse_incoming_tx_pre(info);
            } catch (const std::exception& e) {
                log::error(log::Cat("verify"), "Exception in handle_incoming_tx_pre: {}", e.what());
                info.tvc.m_verifivation_failed = true;
            }
        });
    }
    waiter.wait(&tpool);

    for (auto& info : tx_info) {
        if (!info.result)
            continue;

        if (mempool.have_tx(info.tx_hash)) {
            log::debug(logcat, "tx {} already has a transaction in tx_pool", info.tx_hash);
            info.already_have = true;
        } else if (blockchain.have_tx(info.tx_hash)) {
            log::debug(logcat, "tx {} already has a transaction in tx_pool", info.tx_hash);
            info.already_have = true;
        }
    }

    parse_incoming_tx_accumulated_batch(tx_info, opts.kept_by_block);

    return tx_info;
}

bool core::handle_parsed_txs(
        std::vector<tx_verification_batch_info>& parsed_txs,
        const tx_pool_options& opts,
        uint64_t* blink_rollback_height) {
    ZoneScoped;
    // Caller needs to do this around both this *and* parse_incoming_txs
    // auto lock = incoming_tx_lock();
    auto version = blockchain.get_network_version();
    bool ok = true;
    if (blink_rollback_height)
        *blink_rollback_height = 0;
    tx_pool_options tx_opts;
    for (size_t i = 0; i < parsed_txs.size(); i++) {
        auto& info = parsed_txs[i];
        if (!info.result) {
            ok = false;  // Propagate failures (so this can be chained with parse_incoming_txs
                         // without an intermediate check)
            continue;
        }
        if (opts.kept_by_block)
            blockchain.on_new_tx_from_block(info.tx);
        if (info.already_have)
            continue;  // Not a failure

        const size_t weight = get_transaction_weight(info.tx, info.blob->size());
        const tx_pool_options* local_opts = &opts;
        if (blink_rollback_height && info.approved_blink) {
            // If this is an approved blink then pass a copy of the options with the flag added
            tx_opts = opts;
            tx_opts.approved_blink = true;
            local_opts = &tx_opts;
        }
        if (mempool.add_tx(
                    info.tx,
                    info.tx_hash,
                    *info.blob,
                    weight,
                    info.tvc,
                    *local_opts,
                    version,
                    blink_rollback_height)) {
            log::debug(logcat, "tx added: {}", info.tx_hash);
        } else {
            ok = false;
            if (info.tvc.m_duplicate_nonstandard)
                log::debug(
                        log::Cat("verify"),
                        "Transaction is a duplicate non-standard tx (e.g. state change)");
            else if (info.tvc.m_verifivation_failed)
                log::error(log::Cat("verify"), "Transaction verification failed: {}", info.tx_hash);
            else if (info.tvc.m_verifivation_impossible)
                log::error(
                        log::Cat("verify"),
                        "Transaction verification impossible: {}",
                        info.tx_hash);
        }
    }

    return ok;
}
//-----------------------------------------------------------------------------------------------
std::vector<cryptonote::tx_verification_batch_info> core::handle_incoming_txs(
        const std::vector<std::string>& tx_blobs, const tx_pool_options& opts) {
    auto lock = incoming_tx_lock();
    auto parsed = parse_incoming_txs(tx_blobs, opts);
    // A shared per-host chain reader must not add transactions to the shared txpool: the host writer
    // accepts and stores them, and this daemon reads the pool from the shared database. Parsing is
    // read-only (it returns a well-formed result); only the pool insert is skipped.
    if (!blockchain.db().is_read_only())
        handle_parsed_txs(parsed, opts);
    return parsed;
}
//-----------------------------------------------------------------------------------------------
bool core::handle_incoming_tx(
        const std::string& tx_blob, tx_verification_context& tvc, const tx_pool_options& opts) {
    const std::vector<std::string> tx_blobs{{tx_blob}};
    auto parsed = handle_incoming_txs(tx_blobs, opts);
    parsed[0].blob = &tx_blob;  // Update pointer to the input rather than the copy in case the
                                // caller wants to use it for some reason
    tvc = parsed[0].tvc;
    return parsed[0].result && (parsed[0].already_have || tvc.m_added_to_pool);
}
//-----------------------------------------------------------------------------------------------
std::pair<std::vector<std::shared_ptr<blink_tx>>, std::unordered_set<crypto::hash>>
core::parse_incoming_blinks(const std::vector<serializable_blink_metadata>& blinks) {
    std::pair<std::vector<std::shared_ptr<blink_tx>>, std::unordered_set<crypto::hash>> results;
    auto& [new_blinks, missing_txs] = results;

    if (blockchain.get_network_version() < feature::BLINK)
        return results;

    std::vector<uint8_t> want(
            blinks.size(), false);  // Really bools, but std::vector<bool> is broken.
    size_t want_count = 0;
    // Step 1: figure out which referenced transactions we want to keep:
    // - unknown tx (typically an incoming blink)
    // - in mempool without blink sigs (it's possible to get the tx before the blink signatures)
    // - in a recent, still-mutable block with blink sigs (can happen when syncing blocks before
    // retrieving blink signatures)
    {
        std::vector<crypto::hash> hashes;
        hashes.reserve(blinks.size());
        for (auto& bm : blinks)
            hashes.emplace_back(bm.tx_hash);

        std::unique_lock<Blockchain> lock(blockchain);

        auto tx_block_heights = blockchain.get_transactions_heights(hashes);
        auto immutable_height = blockchain.get_immutable_height();
        for (size_t i = 0; i < blinks.size(); i++) {
            if (tx_block_heights[i] == 0 /*mempool or unknown*/ ||
                tx_block_heights[i] > immutable_height /*mined but not yet immutable*/) {
                want[i] = true;
                want_count++;
            }
        }
    }

    log::debug(
            logcat,
            "Want {} of {} incoming blink signature sets after filtering out immutable txes",
            want_count,
            blinks.size());
    if (!want_count)
        return results;

    // Step 2: filter out any transactions for which we already have a blink signature
    {
        auto mempool_lock = mempool.blink_shared_lock();
        for (size_t i = 0; i < blinks.size(); i++) {
            if (want[i] && mempool.has_blink(blinks[i].tx_hash)) {
                log::debug(
                        logcat,
                        "Ignoring blink data for {}: already have blink signatures",
                        blinks[i].tx_hash);
                want[i] = false;  // Already have it, move along
                want_count--;
            }
        }
    }

    log::debug(
            logcat,
            "Want {} of {} incoming blink signature sets after filtering out existing blink sigs",
            want_count,
            blinks.size());
    if (!want_count)
        return results;

    // Step 3: create new blink_tx objects for txes and add the blink signatures.  We can do all of
    // this without a lock since these are (for now) just local instances.
    new_blinks.reserve(want_count);

    std::unordered_map<uint64_t, std::shared_ptr<const service_nodes::quorum>> quorum_cache;
    for (size_t i = 0; i < blinks.size(); i++) {
        if (!want[i])
            continue;
        auto& bdata = blinks[i];
        new_blinks.push_back(std::make_shared<blink_tx>(bdata.height, bdata.tx_hash));
        auto& blink = *new_blinks.back();

        // Data structure checks (we have more stringent checks for validity later, but if these
        // fail now then there's no point of even trying to do signature validation.
        if (bdata.signature.size() !=
                    bdata.position
                            .size() ||  // Each signature must have an associated quorum position
            bdata.signature.size() != bdata.quorum.size() ||  // and quorum index
            bdata.signature.size() <
                    service_nodes::BLINK_MIN_VOTES *
                            tools::enum_count<blink_tx::subquorum> ||  // too few signatures for
                                                                       // possible validity
            bdata.signature.size() >
                    service_nodes::BLINK_SUBQUORUM_SIZE *
                            tools::enum_count<blink_tx::subquorum> ||  // too many signatures
            blink_tx::quorum_height(bdata.height, blink_tx::subquorum::base) ==
                    0 ||  // Height is too early (no blink quorum height)
            std::any_of(
                    bdata.position.begin(),
                    bdata.position.end(),
                    [](const auto& p) {
                        return p >= service_nodes::BLINK_SUBQUORUM_SIZE;
                    }) ||  // invalid position
            std::any_of(
                    bdata.quorum.begin(),
                    bdata.quorum.end(),
                    [](const auto& qi) {
                        return qi >= tools::enum_count<blink_tx::subquorum>;
                    })  // invalid quorum index
        ) {
            log::info(logcat, "Invalid blink tx {}: invalid signature data", bdata.tx_hash);
            continue;
        }

        bool no_quorum = false;
        std::array<const std::vector<crypto::public_key>*, tools::enum_count<blink_tx::subquorum>>
                validators;
        for (uint8_t qi = 0; qi < tools::enum_count<blink_tx::subquorum>; qi++) {
            auto q_height = blink.quorum_height(static_cast<blink_tx::subquorum>(qi));
            auto& q = quorum_cache[q_height];
            if (!q)
                q = service_node_list.get_quorum(service_nodes::quorum_type::blink, q_height);
            if (!q) {
                log::trace(
                        logcat,
                        "Don't have a quorum for height {} (yet?), ignoring this blink",
                        q_height);
                no_quorum = true;
                break;
            }
            validators[qi] = &q->validators;
        }
        if (no_quorum)
            continue;

        std::vector<std::pair<size_t, std::string>> failures;
        for (size_t s = 0; s < bdata.signature.size(); s++) {
            try {
                blink.add_signature(
                        static_cast<blink_tx::subquorum>(bdata.quorum[s]),
                        bdata.position[s],
                        true /*approved*/,
                        bdata.signature[s],
                        validators[bdata.quorum[s]]->at(bdata.position[s]));
            } catch (const std::exception& e) {
                failures.emplace_back(s, e.what());
            }
        }
        if (blink.approved()) {
            log::info(
                    logcat,
                    "Blink tx {} blink signatures approved with {} signature validation failures",
                    bdata.tx_hash,
                    failures.size());
            for (auto& f : failures)
                log::debug(
                        logcat,
                        "- failure for quorum {}, position {}: {}",
                        int(bdata.quorum[f.first]),
                        int(bdata.position[f.first]),
                        f.second);
        } else {
            std::string blink_error = "Blink validation failed:";
            auto append = std::back_inserter(blink_error);
            for (auto& f : failures)
                fmt::format_to(
                        append,
                        " [{}:{}]: {}",
                        int(bdata.quorum[f.first]),
                        int(bdata.position[f.first]),
                        f.second);
            log::info(logcat, "Invalid blink tx {}: {}", bdata.tx_hash, blink_error);
        }
    }

    return results;
}

int core::add_blinks(const std::vector<std::shared_ptr<blink_tx>>& blinks) {
    int added = 0;
    if (blinks.empty())
        return added;

    auto lock = mempool.blink_unique_lock();

    for (auto& b : blinks)
        if (b->approved())
            if (mempool.add_existing_blink(b))
                added++;

    if (added) {
        log::info(logcat, "Added blink signatures for {} blinks", added);
        long_poll_trigger(mempool);
    }

    return added;
}

//-----------------------------------------------------------------------------------------------
std::future<std::pair<blink_result, std::string>> core::handle_blink_tx(
        const std::string& tx_blob) {
    return quorumnet_send_blink(*this, tx_blob);
}
//-----------------------------------------------------------------------------------------------
bool core::check_tx_semantic(const transaction& tx, bool keeped_by_block) const {
    ZoneScoped;
    if (tx.is_transfer()) {
        if (tx.vin.empty()) {
            log::error(
                    log::Cat("verify"),
                    "tx with empty inputs, rejected for tx id= {}",
                    get_transaction_hash(tx));
            return false;
        }
    } else {
        if (tx.vin.size() != 0) {
            log::error(
                    log::Cat("verify"),
                    "tx type: {} must have 0 inputs, received: {}, rejected for tx id = {}",
                    tx.type,
                    tx.vin.size(),
                    get_transaction_hash(tx));
            return false;
        }
    }

    if (!check_inputs_types_supported(tx)) {
        log::error(
                log::Cat("verify"),
                "unsupported input types for tx id= {}",
                get_transaction_hash(tx));
        return false;
    }

    if (!check_outs_valid(tx)) {
        log::error(
                log::Cat("verify"),
                "tx with invalid outputs, rejected for tx id= {}",
                get_transaction_hash(tx));
        return false;
    }

    if (tx.version >= txversion::v2_ringct) {
        if (tx.rct_signatures.outPk.size() != tx.vout.size()) {
            log::error(
                    log::Cat("verify"),
                    "tx with mismatched vout/outPk count, rejected for tx id= {}",
                    get_transaction_hash(tx));
            return false;
        }
    }

    if (!check_money_overflow(tx)) {
        log::error(
                log::Cat("verify"),
                "tx has money overflow, rejected for tx id= {}",
                get_transaction_hash(tx));
        return false;
    }

    if (tx.version == txversion::v1) {
        uint64_t amount_in = 0;
        get_inputs_money_amount(tx, amount_in);
        uint64_t amount_out = get_outs_money_amount(tx);

        if (amount_in <= amount_out) {
            log::error(
                    log::Cat("verify"),
                    "tx with wrong amounts: ins {}, outs {}, rejected for tx id= {}",
                    amount_in,
                    amount_out,
                    get_transaction_hash(tx));
            return false;
        }
    }

    if (!keeped_by_block &&
        get_transaction_weight(tx) >= blockchain.get_current_cumulative_block_weight_limit() -
                                              COINBASE_BLOB_RESERVED_SIZE) {
        log::error(
                log::Cat("verify"),
                "tx is too large {}, expected not bigger than {}",
                get_transaction_weight(tx),
                blockchain.get_current_cumulative_block_weight_limit() -
                        COINBASE_BLOB_RESERVED_SIZE);
        return false;
    }

    if (!check_tx_inputs_keyimages_diff(tx)) {
        log::error(log::Cat("verify"), "tx uses a single key image more than once");
        return false;
    }

    if (!check_tx_inputs_ring_members_diff(tx)) {
        log::error(log::Cat("verify"), "tx uses duplicate ring members");
        return false;
    }

    if (!check_tx_inputs_keyimages_domain(tx)) {
        log::error(log::Cat("verify"), "tx uses key image not in the valid domain");
        return false;
    }

    return true;
}
//-----------------------------------------------------------------------------------------------
void core::check_service_node_ip_address() {
    if (!m_service_node || m_has_ip_check_disabled || service_node_list.debug_allow_local_ips) {
        return;
    }

    auto service_node_ip = epee::string_tools::get_ip_string_from_int32(m_sn_public_ip);
    auto service_node_address = "tcp://{}:{}"_format(service_node_ip, m_quorumnet_port);
    auto connection_error_callback = [service_node_address]() {
        log::warning(
                globallogcat,
                "Unable to ping configured service node address ({})!",
                service_node_address);
    };

    m_omq->connect_remote(
            oxenmq::address{service_node_address, tools::view_guts(m_service_keys.pub_x25519)},
            [this, connection_error_callback](auto conn) {
                m_omq->request(
                        conn,
                        "ping.ping",
                        [this, conn, connection_error_callback](
                                bool success, const std::vector<std::string>& data) {
                            m_omq->disconnect(conn, 0s);
                            if (!success || data.empty()) {
                                connection_error_callback();
                            } else {
                                log::debug(
                                        logcat,
                                        "Successfully pinged our own service node IP "
                                        "(received: "
                                        "{})",
                                        data.front());
                            }
                        });
            },
            [connection_error_callback](auto, std::string_view) { connection_error_callback(); });
}
//-----------------------------------------------------------------------------------------------
void core::check_service_node_time() {
    if (!is_active_sn())
        return;

    crypto::public_key pubkey = service_node_list.get_random_pubkey();
    auto x_pkey = crypto::null<crypto::x25519_public_key>;
    service_node_list.access_proof(pubkey, [&](auto& proof) { x_pkey = proof.pubkey_x25519; });

    if (!x_pkey)
        return;  // No valid proof from this snode yet

    m_omq->request(
            tools::view_guts(x_pkey),
            "quorum.timestamp",
            [this, pubkey](bool success, std::vector<std::string> data) {
                const time_t local_seconds = time(nullptr);
                log::debug(
                        logcat,
                        "Timestamp message received: {}, local time is: {}",
                        data[0],
                        local_seconds);
                if (success) {
                    int64_t received_seconds;
                    if (tools::parse_int(data[0], received_seconds)) {
                        uint16_t variance;
                        if (received_seconds > local_seconds + 65535 ||
                            received_seconds < local_seconds - 65535) {
                            variance = 65535;
                        } else {
                            variance = std::abs(local_seconds - received_seconds);
                        }
                        std::lock_guard<std::mutex> lk(m_sn_timestamp_mutex);
                        // Records the variance into the record of our performance (m_sn_times)
                        service_nodes::timesync_entry entry{
                                variance <= service_nodes::THRESHOLD_SECONDS_OUT_OF_SYNC};
                        m_sn_times.add(entry);

                        // Counts the number of times we have been out of sync
                        if (m_sn_times.failures() >
                            (m_sn_times.size() * service_nodes::MAXIMUM_EXTERNAL_OUT_OF_SYNC /
                             100)) {
                            log::warning(logcat, "service node time might be out of sync");
                            // If we are out of sync record the other service node as in sync
                            service_node_list.record_timesync_status(pubkey, true);
                        } else {
                            service_node_list.record_timesync_status(
                                    pubkey,
                                    variance <= service_nodes::THRESHOLD_SECONDS_OUT_OF_SYNC);
                        }
                    } else {
                        success = false;
                    }
                }
                service_node_list.record_timestamp_participation(pubkey, success);
            });
}
//-----------------------------------------------------------------------------------------------
bool core::is_key_image_spent(const crypto::key_image& key_image) const {
    return blockchain.have_tx_keyimg_as_spent(key_image);
}
//-----------------------------------------------------------------------------------------------
bool core::are_key_images_spent(
        const std::vector<crypto::key_image>& key_im, std::vector<bool>& spent) const {
    spent.clear();
    for (auto& ki : key_im) {
        spent.push_back(blockchain.have_tx_keyimg_as_spent(ki));
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
size_t core::get_block_sync_size(uint64_t height) const {
    return block_sync_size > 0 ? block_sync_size : BLOCKS_SYNCHRONIZING_DEFAULT_COUNT;
}
//-----------------------------------------------------------------------------------------------
bool core::are_key_images_spent_in_pool(
        const std::vector<crypto::key_image>& key_im, std::vector<bool>& spent) const {
    spent.clear();

    return mempool.check_for_key_images(key_im, spent);
}
//-----------------------------------------------------------------------------------------------
std::optional<std::tuple<int64_t, int64_t, int64_t>> core::get_coinbase_tx_sum(
        uint64_t start_offset, size_t count) {
    std::optional<std::tuple<int64_t, int64_t, int64_t>> result{{0, 0, 0}};
    if (count == 0)
        return result;

    auto& [emission_amount, total_fee_amount, burnt_oxen] = *result;

    // Caching.
    //
    // Requesting this value from the beginning of the chain is very slow, so we cache it.  That
    // still means the first request will be slow, but that's okay.  To prevent a bunch of threads
    // getting backed up trying to calculate this, we lock out more than one thread building the
    // cache at a time if we're requesting a large number of block values at once.  Any other thread
    // requesting will get a nullopt back.

    constexpr uint64_t CACHE_LAG = 30;  // We cache the values up to this many blocks ago; we lag so
                                        // that we don't have to worry about small reorgs
    constexpr uint64_t CACHE_EXCLUSIVE =
            1000;  // If we need to load more than this, we block out other threads

    // Check if we have a cacheable from-the-beginning result
    uint64_t cache_to = 0;
    std::chrono::steady_clock::time_point cache_build_started;
    if (start_offset == 0) {
        uint64_t height = blockchain.get_current_blockchain_height();
        if (count > height)
            count = height;
        cache_to = height - std::min(CACHE_LAG, height);
        {
            std::shared_lock lock{m_coinbase_cache.mutex};
            if (m_coinbase_cache.height && count >= m_coinbase_cache.height) {
                emission_amount = m_coinbase_cache.emissions;
                total_fee_amount = m_coinbase_cache.fees;
                burnt_oxen = m_coinbase_cache.burnt;
                start_offset = m_coinbase_cache.height + 1;
                count -= m_coinbase_cache.height;
            }
            // else don't change anything; we need a subset of blocks that ends before the cache.

            if (cache_to <= m_coinbase_cache.height)
                cache_to = 0;  // Cache doesn't need updating
        }

        // If we're loading a lot then acquire an exclusive lock, recheck our variables, and block
        // out other threads until we're done.  (We don't do this if we're only loading a few
        // because even if we have some competing cache updates they don't hurt anything).
        if (cache_to > 0 && count > CACHE_EXCLUSIVE) {
            std::unique_lock lock{m_coinbase_cache.mutex};
            if (m_coinbase_cache.building)
                return std::nullopt;  // Another thread is already updating the cache

            if (m_coinbase_cache.height && m_coinbase_cache.height >= start_offset) {
                // Someone else updated the cache while we were acquiring the unique lock, so update
                // our variables
                if (m_coinbase_cache.height >= start_offset + count) {
                    // The cache is now *beyond* us, which means we can't use it, so reset
                    // start/count back to what they were originally.
                    count += start_offset - 1;
                    start_offset = 0;
                    cache_to = 0;
                } else {
                    // The cache is updated and we can still use it, so update our variables.
                    emission_amount = m_coinbase_cache.emissions;
                    total_fee_amount = m_coinbase_cache.fees;
                    burnt_oxen = m_coinbase_cache.burnt;
                    count -= m_coinbase_cache.height - start_offset + 1;
                    start_offset = m_coinbase_cache.height + 1;
                }
            }
            if (cache_to > 0 && count > CACHE_EXCLUSIVE) {
                cache_build_started = std::chrono::steady_clock::now();
                m_coinbase_cache.building = true;  // Block out other threads until we're done
                log::info(
                        logcat,
                        "Starting slow cache build request for get_coinbase_tx_sum({}, {})",
                        start_offset,
                        count);
            }
        }
    }

    const uint64_t end = start_offset + count - 1;
    blockchain.for_blocks_range(
            start_offset,
            end,
            [this, &cache_to, &result, &cache_build_started](
                    uint64_t height, const crypto::hash& hash, const block& b) {
                auto& [emission_amount, total_fee_amount, burnt_oxen] = *result;
                std::vector<transaction> txs;
                auto coinbase_amount = static_cast<int64_t>(get_outs_money_amount(b.miner_tx));
                blockchain.get_transactions(b.tx_hashes, txs);
                int64_t tx_fee_amount = 0;
                for (const auto& tx : txs) {
                    tx_fee_amount += static_cast<int64_t>(
                            get_tx_miner_fee(tx, b.major_version >= feature::FEE_BURNING));
                    if (b.major_version >= feature::FEE_BURNING) {
                        burnt_oxen +=
                                static_cast<int64_t>(get_burned_amount_from_tx_extra(tx.extra));
                    }
                }

                emission_amount += coinbase_amount - tx_fee_amount;
                total_fee_amount += tx_fee_amount;
                if (cache_to && cache_to == height) {
                    std::unique_lock lock{m_coinbase_cache.mutex};
                    if (m_coinbase_cache.height < height) {
                        m_coinbase_cache.height = height;
                        m_coinbase_cache.emissions = emission_amount;
                        m_coinbase_cache.fees = total_fee_amount;
                        m_coinbase_cache.burnt = burnt_oxen;
                    }
                    if (m_coinbase_cache.building) {
                        m_coinbase_cache.building = false;
                        log::info(
                                logcat,
                                "Finishing cache build for get_coinbase_tx_sum in {} s",
                                dseconds{std::chrono::steady_clock::now() - cache_build_started}
                                        .count());
                    }
                    cache_to = 0;
                }
                return true;
            });

    return result;
}
//-----------------------------------------------------------------------------------------------
bool core::check_tx_inputs_keyimages_diff(const transaction& tx) const {
    std::unordered_set<crypto::key_image> ki;
    for (const auto& in : tx.vin) {
        CHECKED_GET_SPECIFIC_VARIANT(in, txin_to_key, tokey_in, false);
        if (!ki.insert(tokey_in.k_image).second)
            return false;
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
bool core::check_tx_inputs_ring_members_diff(const transaction& tx) const {
    const auto version = blockchain.get_network_version();
    for (const auto& in : tx.vin) {
        CHECKED_GET_SPECIFIC_VARIANT(in, txin_to_key, tokey_in, false);
        for (size_t n = 1; n < tokey_in.key_offsets.size(); ++n)
            if (tokey_in.key_offsets[n] == 0)
                return false;
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
bool core::check_tx_inputs_keyimages_domain(const transaction& tx) const {
    std::unordered_set<crypto::key_image> ki;
    for (const auto& in : tx.vin) {
        CHECKED_GET_SPECIFIC_VARIANT(in, txin_to_key, tokey_in, false);
        if (!(rct::scalarmultKey(rct::ki2rct(tokey_in.k_image), rct::curveOrder()) ==
              rct::identity()))
            return false;
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
bool core::relay_txpool_transactions() {
    // we attempt to relay txes that should be relayed, but were not
    std::vector<std::pair<crypto::hash, std::string>> txs;
    if (mempool.get_relayable_transactions(txs) && !txs.empty()) {
        cryptonote_connection_context fake_context{};
        tx_verification_context tvc{};
        NOTIFY_NEW_TRANSACTIONS::request r{};
        for (auto it = txs.begin(); it != txs.end(); ++it) {
            r.txs.push_back(it->second);
        }
        get_protocol()->relay_transactions(r, fake_context);
        mempool.set_relayed(txs);
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
bool core::submit_uptime_proof() {
    if (!m_service_node)
        return true;

    try {
        cryptonote_connection_context fake_context{};
        bool relayed;
        auto height = blockchain.get_current_blockchain_height() -
                      1;  // -1 or would use new rules 1 block too early
        auto hf_version = get_network_version(m_nettype, height);

        auto proof = service_node_list.generate_uptime_proof(
                hf_version,
                m_sn_public_ip,
                storage_https_port(),
                storage_omq_port(),
                ss_version,
                m_quorumnet_port,
                srouter_version,
                lokinet_version);
        auto req = proof.generate_request(hf_version);
        relayed = get_protocol()->relay_uptime_proof(req, fake_context);

        if (relayed)
            log::info(
                    globallogcat,
                    fg(fmt::terminal_color::cyan),
                    "Submitted uptime-proof for Service Node (yours): {}",
                    m_service_keys.pub);
    } catch (const std::exception& e) {
        log::error(logcat, "Failed to generate/submit uptime proof: {}", e.what());
        return false;
    }
    return true;
}

bool core::proof_filter_t::insert(const NOTIFY_BTENCODED_UPTIME_PROOF::request& req) {
    crypto::hash proof_hash;
    crypto_generichash_blake2b_state st;
    crypto_generichash_blake2b_init(&st, nullptr, 0, proof_hash.size());
    crypto_generichash_blake2b_update(
            &st, reinterpret_cast<const unsigned char*>(req.proof.data()), req.proof.size());
    if (req.sig)
        crypto_generichash_blake2b_update(
                &st, reinterpret_cast<const unsigned char*>(req.sig->data()), req.sig->size());
    crypto_generichash_blake2b_update(
            &st, reinterpret_cast<const unsigned char*>(req.ed_sig.data()), req.ed_sig.size());
    crypto_generichash_blake2b_final(&st, proof_hash.data(), proof_hash.size());

    std::lock_guard lock{mut};
    if (auto now = std::chrono::steady_clock::now(); now >= rotate) {
        seen_old.clear();
        std::swap(seen, seen_old);
        rotate = now + ROTATE_INTERVAL;
    }
    if (seen.count(proof_hash) || seen_old.count(proof_hash))
        return false;
    seen.insert(proof_hash);
    return true;
}

//-----------------------------------------------------------------------------------------------
bool core::handle_uptime_proof(
        const NOTIFY_BTENCODED_UPTIME_PROOF::request& req, bool& my_uptime_proof_confirmation) {
    ZoneScoped;

    if (!proof_filter.insert(req)) {
        log::debug(logcat, "Ignoring recently received duplicate proof");
        return false;
    }

    std::unique_ptr<uptime_proof::Proof> proof;
    try {
        // height -1 or would use new rules 1 block too early
        proof = std::make_unique<uptime_proof::Proof>(
                get_network_version(m_nettype, blockchain.get_current_blockchain_height() - 1),
                m_nettype,
                req.proof);

        // devnet/stagenet don't have storage server or lokinet, so these should be 0; everywhere
        // else they should be non-zero.
        if (!get_config(m_nettype).HAVE_STORAGE_SERVER) {
            if (proof->storage_omq_port != 0 || proof->storage_https_port != 0)
                throw oxen::traced<std::runtime_error>{
                        "Invalid storage port(s) in proof: devnet storage ports must be 0"};
        } else {
            if (proof->storage_omq_port == 0 || proof->storage_https_port == 0)
                throw oxen::traced<std::runtime_error>{
                        "Invalid storage port(s) in proof: storage ports cannot be 0"};
        }

    } catch (const std::exception& e) {
        log::warning(logcat, "Service node proof deserialization failed: {}", e.what());
        return false;
    }

    proof->sig_ed25519 = tools::make_from_guts<crypto::ed25519_signature>(req.ed_sig);
    crypto::x25519_public_key x_pkey{};
    auto pubkey = proof->pubkey();
    bool result = service_node_list.handle_uptime_proof(
            std::move(proof), my_uptime_proof_confirmation, x_pkey);
    if (result && service_node_list.is_active_service_node(pubkey) && x_pkey) {
        oxenmq::pubkey_set added;
        added.insert(tools::copy_guts(x_pkey));
        m_omq->update_active_sns(added, {} /*removed*/);
    }
    return result;
}
//-----------------------------------------------------------------------------------------------
crypto::hash core::on_transaction_relayed(const std::string& tx_blob) {
    std::vector<std::pair<crypto::hash, std::string>> txs;
    cryptonote::transaction tx;
    crypto::hash tx_hash;
    if (!parse_and_validate_tx_from_blob(tx_blob, tx, tx_hash)) {
        log::error(logcat, "Failed to parse relayed transaction");
        return crypto::null<crypto::hash>;
    }
    txs.push_back(std::make_pair(tx_hash, std::move(tx_blob)));
    mempool.set_relayed(txs);
    return tx_hash;
}
//-----------------------------------------------------------------------------------------------
bool core::relay_service_node_votes() {
    auto height = blockchain.get_current_blockchain_height();
    auto hf_version = get_network_version(m_nettype, height);

    auto quorum_votes = m_quorum_cop.get_relayable_votes(height, hf_version, true);
    auto p2p_votes = m_quorum_cop.get_relayable_votes(height, hf_version, false);
    if (!quorum_votes.empty() && m_quorumnet_state && m_service_node)
        quorumnet_relay_obligation_votes(m_quorumnet_state, quorum_votes);

    // A read-only shared-chain reader ingests no blocks over p2p, so it keeps only a thin set of
    // p2p peers and frequently has no synchronized peer to flood a checkpoint vote to at relay
    // time.  Its checkpoint votes then never reach the random obligations-quorum observers that
    // record checkpoint participation, so it is decommissioned for Missed Checkpoints despite
    // voting on time.  Readers additionally relay their checkpoint votes over quorumnet (the same
    // robust transport their obligation votes already use); a recipient re-floods them into p2p so
    // the observers receive them.  Gated on read-only so normal service nodes and the dedicated
    // writer are byte-for-byte unchanged (they still relay checkpoints over p2p only, below).
    if (!p2p_votes.empty() && m_quorumnet_state && m_service_node && blockchain.has_db() &&
        blockchain.db().is_read_only())
        quorumnet_relay_checkpoint_votes(m_quorumnet_state, p2p_votes);

    if (!p2p_votes.empty()) {
        NOTIFY_NEW_SERVICE_NODE_VOTE::request req{};
        req.votes = std::move(p2p_votes);
        cryptonote_connection_context fake_context{};
        get_protocol()->relay_service_node_votes(req, fake_context);
    }

    return true;
}
void core::set_service_node_votes_relayed(const std::vector<service_nodes::quorum_vote_t>& votes) {
    m_quorum_cop.set_votes_relayed(votes);
}
void core::reflood_checkpoint_vote(const service_nodes::quorum_vote_t& vote) {
    NOTIFY_NEW_SERVICE_NODE_VOTE::request req{};
    req.votes.push_back(vote);
    cryptonote_connection_context fake_context{};
    if (auto* protocol = get_protocol())
        protocol->relay_service_node_votes(req, fake_context);
}

// Attempts to build a block_complete_entry containing the block and any referenced transactions in
// the block.  Transactions are looked up in the mempool.
//
// Throws on error (such as failing to parse the block or failing to find a referenced tx).
block_complete_entry get_block_complete_entry(block& b, tx_memory_pool& pool) {
    block_complete_entry bce = {};
    bce.block = cryptonote::block_to_blob(b);
    for (const auto& tx_hash : b.tx_hashes) {

        if (std::string txblob; pool.get_transaction(tx_hash, txblob) && !txblob.empty()) {
            bce.txs.push_back(std::move(txblob));
            continue;
        }

        throw std::runtime_error{"Transaction {} not found in pool"_format(tx_hash)};
    }
    return bce;
}
//-----------------------------------------------------------------------------------------------
bool core::load_fallback_miner_key(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        log::error(logcat, "fallback signer key file: {} is not a readable file", path.string());
        return false;
    }
#ifndef _WIN32
    auto perms = fs::status(path, ec).permissions();
    if (!ec && (perms & (fs::perms::group_all | fs::perms::others_all)) != fs::perms::none)
        log::warning(
                logcat,
                "fallback signer key file: {} is accessible by other users; chmod 600 it",
                path.string());
#endif
    std::string hex;
    if (!tools::slurp_file(path, hex)) {
        log::error(logcat, "fallback signer key file: failed to read {}", path.string());
        return false;
    }
    while (!hex.empty() && std::isspace(static_cast<unsigned char>(hex.back())))
        hex.pop_back();
    crypto::public_key pub;
    if (!tools::try_load_from_hex_guts(hex, m_fallback_miner_key) ||
        !crypto::secret_key_to_public_key(m_fallback_miner_key, pub)) {
        m_fallback_miner_key = crypto::null<crypto::secret_key>;
        log::error(logcat, "fallback signer key file: expected a 64-hex-character secret key");
        return false;
    }
    const auto& allowed = get_net_config().FALLBACK_MINER_PUBKEYS;
    bool authorized = std::any_of(allowed.begin(), allowed.end(), [&](std::string_view hexpk) {
        crypto::public_key pk;
        return tools::try_load_from_hex_guts(hexpk, pk) && pk == pub;
    });
    if (!authorized) {
        m_fallback_miner_key = crypto::null<crypto::secret_key>;
        log::error(
                logcat,
                "Fallback miner key {} is not in this network's FALLBACK_MINER_PUBKEYS; refusing "
                "to start",
                pub);
        return false;
    }
    log::info(
            logcat,
            "Fallback miner key {} loaded (delay {} rounds)",
            pub,
            m_fallback_miner_delay_rounds);
    return true;
}
//-----------------------------------------------------------------------------------------------
// Staggered fallback miners: a backup holds its block back for its configured rounds past the
// fallback timestamp, so the primary produces unless it is down.
bool core::fallback_miner_may_produce(const block& b) {
    if (m_fallback_miner_delay_rounds == 0)
        return true;
    const uint64_t height = b.get_height();
    if (height == 0)
        return true;
    const uint64_t prev_ts = blockchain.db().get_block_timestamp(height - 1);
    auto t = pulse::get_round_timings(blockchain, height, prev_ts);
    if (!t)
        return true;
    const auto earliest = t->miner_fallback_timestamp +
                          get_net_config().PULSE_ROUND_TIMEOUT * m_fallback_miner_delay_rounds;
    const auto now = pulse::clock::now();
    if (now >= earliest)
        return true;
    log::debug(
            logcat,
            "Fallback miner holding block {} for {}s more (delay {} rounds)",
            height,
            std::chrono::duration_cast<std::chrono::seconds>(earliest - now).count(),
            m_fallback_miner_delay_rounds);
    return false;
}
//-----------------------------------------------------------------------------------------------
void core::try_produce_fallback_block() {
    // Pulse-recovery (hf22_sn_policy snode_revision 1): pure signature-based Pulse fallback. When a
    // Pulse round has failed, an authorized fallback node emits the next block directly - built as an
    // ordinary (non-Pulse) block, signed with its fallback key in handle_block_found, and accepted
    // without PoW by verify_block_pow in the Pulse-recovery era. No mining. Runs on a single-threaded
    // 1s OMQ timer (no overlap), and handle_block_found is self-locking. Inert before Pulse-recovery
    // activates; only registered when a fallback key is loaded.
    const uint64_t height = blockchain.get_current_blockchain_height();  // height of the next block
    if (height == 0)
        return;
    if (auto [ver, rev] = get_network_version_revision(blockchain.nettype(), height);
        !feature::pulse_recovery(ver, rev))
        return;
    if (height <= m_last_fallback_height)
        return;  // already emitted a fallback for this height

    // Cheap timing gate first, so we don't build a full template every tick: only proceed once
    // Pulse's fallback window for this height, plus this node's stagger delay, has elapsed.
    const uint64_t prev_ts = blockchain.db().get_block_timestamp(height - 1);
    if (auto t = pulse::get_round_timings(blockchain, height, prev_ts)) {
        const auto earliest = t->miner_fallback_timestamp +
                              get_net_config().PULSE_ROUND_TIMEOUT * m_fallback_miner_delay_rounds;
        if (pulse::clock::now() < earliest)
            return;
    }

    // Reward recipient is immaterial: the per-block coinbase is 0 under reward batching (HF16+);
    // rewards batch to service nodes via the block leader. The governance address is used purely as
    // a valid placeholder for the zero-value coinbase.
    cryptonote::address_parse_info payout{};
    if (!cryptonote::get_account_address_from_str(
                payout, m_nettype, get_config(m_nettype).GOVERNANCE_WALLET_ADDRESS[0]))
        return;

    cryptonote::block b{};
    cryptonote::difficulty_type diffic = 0;
    uint64_t tmpl_height = 0, expected_reward = 0;
    if (!blockchain.create_next_miner_block_template(
                b, payout.address, diffic, tmpl_height, expected_reward, std::string{}))
        return;

    // create_next_miner_block_template leaves block_header::_height unset (0). For an hf22
    // (major-version-22) block the Oxen-10-interop serialization ALWAYS writes the
    // oxen10_pulse_producer field (a 32-byte pubkey) on the write side, but SKIPS reading it when
    // _height == 0. So a _height==0 block serializes 32 bytes the parser never consumes ("not all
    // data consumed (32)") and the re-parse in handle_block_found fails, so the fallback block can
    // never be added. The Pulse producer always populates this; the signature fallback must too.
    // _height is not part of the hf22 block hash, so setting it does not affect the signature.
    b._height = tmpl_height;

    // Do NOT overwrite b.reward here. create_block_template_internal already sets
    // b.reward = block_rewards = construct_miner_tx's accrued per-block reward
    // (service_node_total + tx fees), which is exactly what the hf19+ reward-batching check in
    // validate_block_rewards requires. The template's `expected_reward` out-param is the FEE total
    // only (fill_block_template's best_reward), so assigning b.reward = expected_reward would drop
    // service_node_total and make every signed-fallback block fail with
    // "block reward for batching is incorrect: 0 != <SN reward>", stalling the chain when Pulse
    // fails over to the signer (empirically reproduced). b.reward is serialized in the
    // Oxen-10-interop block body, not the header, so it is not part of the hf22 block hash and does
    // not affect the fallback signature either way.

    cryptonote::block_verification_context bvc = {};
    // handle_block_found signs the block with the fallback key and re-checks the stagger gate.
    if (handle_block_found(b, bvc))
        m_last_fallback_height = height;
    else
        log::debug(
                logcat, "Pulse-recovery signature fallback for height {} not accepted this tick", height);
}
//-----------------------------------------------------------------------------------------------
bool core::handle_block_found(block& b, block_verification_context& bvc) {
    ZoneScoped;
    bvc = {};
    std::vector<block_complete_entry> blocks;
    miner.pause();
    {
        OXEN_DEFER {
            miner.resume();
        };

        // HF22 fallback miner blocks are signed BEFORE serializing for broadcast: blocks[0] is
        // what gets relayed to peers, and get_block_hash excludes signatures so the hash is stable.
        if (b.major_version >= hf::hf22_sn_policy && !b.has_pulse() &&
                m_fallback_miner_key != crypto::null<crypto::secret_key>) {
            if (!fallback_miner_may_produce(b))
                return false;
            crypto::public_key fallback_pub;
            crypto::secret_key_to_public_key(m_fallback_miner_key, fallback_pub);
            crypto::signature sig;
            crypto::generate_signature(get_block_hash(b), fallback_pub, m_fallback_miner_key, sig);
            b.signatures = {service_nodes::quorum_signature{
                    service_nodes::FALLBACK_MINER_VOTER_INDEX, sig}};
        }

        try {
            blocks.push_back(get_block_complete_entry(b, mempool));
        } catch (const std::exception& e) {
            log::error(logcat, "Cannot add block: {}", e.what());
            return false;
        }

        // Shared per-host chain reader acting as the Pulse block producer: it cannot commit the
        // block to the read-only chain database (the host writer commits it, and this daemon then
        // sees it through the shared database), but it must still relay the block it produced so the
        // writer and the other peers receive it. Skip the local add and just broadcast.
        if (blockchain.db().is_read_only()) {
            cryptonote_connection_context exclude_context{};
            NOTIFY_NEW_FLUFFY_BLOCK::request arg{};
            arg.current_blockchain_height = blockchain.get_current_blockchain_height();
            arg.b = blocks[0];
            m_pprotocol->relay_block(arg, exclude_context);
            return true;
        }

        std::vector<block> pblocks;
        if (!prepare_handle_incoming_blocks(blocks, pblocks)) {
            log::error(logcat, "Block found, but failed to prepare to add");
            return false;
        }

        // add_new_block will verify block and set bvc.m_verification_failed accordingly
        add_new_block(b, bvc, nullptr /*checkpoint*/);
        cleanup_handle_incoming_blocks(true);
        miner.on_block_chain_update();
    }

    if (bvc.m_verifivation_failed) {
        bool pulse = b.has_pulse();
        log::error(
                log::Cat("verify"),
                "{} block failed verification\n{}",
                (pulse ? "Pulse" : "Mined"),
                cryptonote::obj_to_json_str(b));
        return false;
    } else if (bvc.m_added_to_main_chain) {
        std::unordered_set<crypto::hash> missed_txs;
        std::vector<std::string> txs;
        blockchain.get_transactions_blobs(b.tx_hashes, txs, &missed_txs);
        if (missed_txs.size() &&
            blockchain.get_block_id_by_height(b.get_height()) != get_block_hash(b)) {
            log::info(
                    logcat,
                    "Block found but, seems that reorganize just happened after that, do not relay "
                    "this block");
            return true;
        }
        CHECK_AND_ASSERT_MES(
                txs.size() == b.tx_hashes.size() && !missed_txs.size(),
                false,
                "can't find some transactions in found block:{} txs.size()={}, "
                "b.tx_hashes.size()={}, missed_txs.size()={}",
                get_block_hash(b),
                txs.size(),
                b.tx_hashes.size(),
                missed_txs.size());

        cryptonote_connection_context exclude_context{};
        NOTIFY_NEW_FLUFFY_BLOCK::request arg{};
        arg.current_blockchain_height = blockchain.get_current_blockchain_height();
        arg.b = blocks[0];

        m_pprotocol->relay_block(arg, exclude_context);
    }
    return true;
}
//-----------------------------------------------------------------------------------------------
void core::on_synchronized() {
    miner.on_synchronized();
}
//-----------------------------------------------------------------------------------------------
void core::safesyncmode(const bool onoff) {
    blockchain.safesyncmode(onoff);
}
//-----------------------------------------------------------------------------------------------
bool core::add_new_block(
        const block& b, block_verification_context& bvc, checkpoint_t const* checkpoint) {

    bool result = blockchain.add_new_block(b, bvc, checkpoint);
    if (result) {
        // Shared per-host chain writer: a committed block is forward progress, so refresh the
        // self-fence heartbeat here, per block, rather than only on the core idle loop. During a
        // bulk-sync batch the idle loop can be starved for longer than the fence timeout while the
        // writer is in fact steadily committing blocks; ticking here keeps a slow-but-progressing
        // writer (notably the SQLite backend, whose batch commits are slower) from false-fencing,
        // while a writer truly hung on a single block still trips the watchdog.
        if (m_shared_chain_writer && m_fence_watchdog)
            m_fence_watchdog->heartbeat();
        relay_service_node_votes();  // NOTE: nop if synchronising due to not accepting votes whilst
                                     // syncing
    }
    return result;
}
//-----------------------------------------------------------------------------------------------
bool core::prepare_handle_incoming_blocks(
        const std::vector<block_complete_entry>& blocks_entry, std::vector<block>& blocks) {
    m_incoming_tx_lock.lock();
    // Shared per-host chain reader: the chain database is read-only and the writer commits blocks,
    // which this daemon then sees through the shared database. Do not ingest blocks over p2p, since
    // starting a write batch on the read-only database fails; drop them. The lock is still held for
    // the paired cleanup_handle_incoming_blocks to release.
    if (blockchain.db().is_read_only())
        return true;
    if (!blockchain.prepare_handle_incoming_blocks(blocks_entry, blocks)) {
        cleanup_handle_incoming_blocks(false);
        return false;
    }
    return true;
}

//-----------------------------------------------------------------------------------------------
bool core::cleanup_handle_incoming_blocks(bool force_sync) {
    // A shared per-host chain reader never started a write batch in prepare_handle_incoming_blocks,
    // so there is nothing to finalise; just release the lock prepare took.
    if (blockchain.db().is_read_only()) {
        m_incoming_tx_lock.unlock();
        return true;
    }
    bool success = false;
    try {
        success = blockchain.cleanup_handle_incoming_blocks(force_sync);
    } catch (...) {
    }
    m_incoming_tx_lock.unlock();
    return success;
}

//-----------------------------------------------------------------------------------------------
bool core::handle_incoming_block(
        const std::string& block_blob,
        const block* b,
        block_verification_context& bvc,
        checkpoint_t* checkpoint,
        bool update_miner_blocktemplate) {
    ZoneScoped;
    TRY_ENTRY();
    bvc = {};

    // Shared per-host chain reader: do not ingest blocks over p2p. The writer commits them and this
    // daemon sees them through the shared read-only database, so drop the incoming block silently.
    if (blockchain.db().is_read_only())
        return true;

    // note: we assume block weight is always >= block blob size, so we check incoming
    // blob size against the block weight limit, which acts as a sanity check without
    // having to parse/weigh first; in fact, since the block blob is the block header
    // plus the tx hashes, the weight will typically be much larger than the blob size
    if (block_blob.size() >
        blockchain.get_current_cumulative_block_weight_limit() + BLOCK_SIZE_SANITY_LEEWAY) {
        log::info(
                logcat,
                "WRONG BLOCK BLOB, sanity check failed on size {}, rejected",
                block_blob.size());
        bvc.m_verifivation_failed = true;
        return false;
    }

    if (((size_t)-1) <= 0xffffffff && block_blob.size() >= 0x3fffffff)
        log::warning(
                logcat, "This block's size is {}, closing on the 32 bit limit", block_blob.size());

    CHECK_AND_ASSERT_MES(
            update_checkpoints_from_json_file(),
            false,
            "One or more checkpoints loaded from json conflicted with existing checkpoints.");

    block lb;
    if (!b) {
        crypto::hash block_hash;
        if (!parse_and_validate_block_from_blob(block_blob, lb, block_hash)) {
            log::info(logcat, "Failed to parse and validate new block");
            bvc.m_verifivation_failed = true;
            return false;
        }
        b = &lb;
    }

    add_new_block(*b, bvc, checkpoint);
    if (update_miner_blocktemplate && bvc.m_added_to_main_chain)
        miner.on_block_chain_update();
    return true;

    CATCH_ENTRY("core::handle_incoming_block()", false);
}

void core::update_omq_sns() {
    // TODO: let callers (e.g. lokinet, ss) subscribe to callbacks when this fires
    oxenmq::pubkey_set active_sns;
    service_node_list.copy_x25519_pubkeys(std::inserter(active_sns, active_sns.end()), m_nettype);
    m_omq->set_active_sns(std::move(active_sns));
}

static bool check_external_ping(
        time_t last_ping, std::chrono::seconds lifetime, std::string_view what) {
    const std::chrono::seconds elapsed{std::time(nullptr) - last_ping};
    if (elapsed > lifetime) {
        log::warning(
                logcat,
                "Have not heard from {} {}",
                what,
                (!last_ping ? "since starting"
                            : "since more than " + tools::get_human_readable_timespan(elapsed) +
                                      " ago"));
        return false;
    }
    return true;
}
void core::reset_proof_interval() {
    m_check_uptime_proof_interval.reset();
}
//-----------------------------------------------------------------------------------------------
void core::do_uptime_proof_call() {
    std::vector<service_nodes::service_node_pubkey_info> const states =
            service_node_list.get_service_node_list_state({m_service_keys.pub});

    // wait one block before starting uptime proofs (but not on testnet/devnet, where we sometimes
    // have mass registrations/deregistrations where the waiting causes problems).
    uint64_t delay_blocks = m_nettype == network_type::MAINNET ? 1 : 0;
    if (!states.empty() && (states[0].info->registration_height + delay_blocks) <
                                   blockchain.get_current_blockchain_height()) {
        m_check_uptime_proof_interval.do_call([this]() {
            // This timer is not perfectly precise and can leak seconds slightly, so send the uptime
            // proof if we are within half a tick of the target time.  (Essentially our target proof
            // window becomes the first time this triggers in the 59.75-60.25 minute window).
            uint64_t next_proof_time = 0;
            service_node_list.access_proof(
                    m_service_keys.pub, [&](auto& proof) { next_proof_time = proof.timestamp; });
            auto& netconf = get_net_config();
            next_proof_time +=
                    std::chrono::seconds{
                            netconf.UPTIME_PROOF_FREQUENCY -
                            netconf.UPTIME_PROOF_CHECK_INTERVAL / 2}
                            .count();

            if ((uint64_t)std::time(nullptr) < next_proof_time)
                return;

            auto pubkey = service_node_list.find_public_key(m_service_keys.pub_x25519);
            if (pubkey && pubkey != m_service_keys.pub &&
                service_node_list.is_service_node(pubkey)) {
                log::error(
                        globallogcat,
                        fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                        "Failed to submit uptime proof: another service node on the network is "
                        "using the same ed/x25519 keys as this service node. This typically means "
                        "both have the same 'key_ed25519' private key file.");
                return;
            }

            {
                std::vector<crypto::public_key> sn_pks;
                auto sns = service_node_list.get_service_node_list_state();
                sn_pks.reserve(sns.size());
                for (const auto& sni : sns)
                    sn_pks.push_back(sni.pubkey);

                service_node_list.for_each_service_node_info_and_proof(
                        sn_pks.begin(), sn_pks.end(), [&](auto& pk, auto& /*sni*/, auto& proof) {
                            if (pk != m_service_keys.pub &&
                                proof.proof->public_ip == m_sn_public_ip &&
                                (proof.proof->qnet_port == m_quorumnet_port ||
                                 (netconf.HAVE_STORAGE_SERVER &&
                                  (proof.proof->storage_https_port == storage_https_port() ||
                                   proof.proof->storage_omq_port == storage_omq_port()))))
                                log::error(
                                        globallogcat,
                                        fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                                        "Another service node ({}) is broadcasting the same public "
                                        "IP and ports as this service node ({}:{}[qnet], "
                                        ":{}[SS-HTTP], :{}[SS-OMQ]). This will lead to "
                                        "deregistration of one or both service nodes if not "
                                        "corrected. (Do both service nodes have the correct IP for "
                                        "the service-node-public-ip setting?)",
                                        pk,
                                        epee::string_tools::get_ip_string_from_int32(
                                                m_sn_public_ip),
                                        proof.proof->qnet_port,
                                        proof.proof->storage_https_port,
                                        proof.proof->storage_omq_port);
                        });
            }

            if (netconf.HAVE_STORAGE_SERVER && !check_external_ping(
                                                       m_last_storage_server_ping,
                                                       get_net_config().UPTIME_PROOF_FREQUENCY,
                                                       "the storage server")) {
                log::error(
                        globallogcat,
                        fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                        "Failed to submit uptime proof: have not heard from the storage server "
                        "recently. Make sure that it is running! It is required to run "
                        "alongside the Oxen daemon");
                return;
            }
            if (netconf.HAVE_LOKINET &&
                !check_external_ping(
                        m_last_lokinet_ping, get_net_config().UPTIME_PROOF_FREQUENCY, "Lokinet")) {
                log::error(
                        globallogcat,
                        fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                        "Failed to submit uptime proof: have not heard from lokinet recently. "
                        "Make sure that it is running! It is required to run alongside the "
                        "Oxen daemon");
                return;
            }
            if (netconf.HAVE_SESSION_ROUTER && !check_external_ping(
                                                       m_last_srouter_ping,
                                                       get_net_config().UPTIME_PROOF_FREQUENCY,
                                                       "Session Router")) {
                log::error(
                        globallogcat,
                        fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                        "Failed to submit uptime proof: have not heard from Session Router "
                        "recently. Make sure that it is running! It is required to run "
                        "alongside the Oxen daemon");
                return;
            }

            // L2 RPC / event syncing is only required once the chain reaches the ETH_BLS era
            // (HF21+).  Before that, allow service nodes to submit uptime proofs without any L2
            // connectivity.
            if (blockchain.get_network_version() >= cryptonote::feature::ETH_BLS) {
                auto l2_update_age = l2_tracker().latest_height_age();
                if (!l2_update_age || *l2_update_age > netconf.UPTIME_PROOF_FREQUENCY) {
                    log::error(
                            globallogcat,
                            fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                            "Failed to submit uptime proof: the L2 RPC provider has not responded "
                            "since {}.  Make sure the L2 RPC provider configuration is correct, "
                            "and consider adding a backup provider for redundancy.",
                            l2_update_age ? "{} ago"_format(tools::friendly_duration(*l2_update_age))
                                          : "startup");
                    return;
                }

                // Allow the synced blocks to be up to L2_TRACKER_SAFE_BLOCKS, because that's what
                // we require for proper pulse participation, and so it is a valid refresh period
                // to be slightly under that interval.  We need the threshold here to be longer than
                // the refresh interval because otherwise it's entirely possible for this code to
                // land in between a height update and a getLogs call, and trigger spurious
                // instances of this error.  (Or worse: with both on the same interval, this timer
                // could get stuck in between height+getLogs calls and never seen proofs).
                eth::L2Tracker::L2Heights l2_heights = l2_tracker().get_l2_heights();
                if (l2_heights.latest >= l2_heights.synced + netconf.L2_TRACKER_SAFE_BLOCKS) {
                    // Don't log this as an error in the first couple minutes, because L2 rate log
                    // size and rate limiting often needs 30s+ to fetch all logs from the past 30
                    // minutes of L2 blocks on startup.
                    auto level = std::chrono::seconds{time(nullptr) - get_start_time()} >= 2min
                                       ? log::Level::err
                                       : log::Level::debug;
                    log::log(
                            globallogcat,
                            level,
                            fg(fmt::terminal_color::red) | fmt::emphasis::bold,
                            "Failed to submit uptime proof: L2 events are not yet synced "
                            "to the latest known L2 height {} ({} blocks behind). Check your "
                            "L2 provider's dashboard for request health or the logs of "
                            "your local Arbitrum node to ensure the getLogs requests are being "
                            "handled successfully",
                            l2_heights.latest,
                            l2_heights.latest - l2_heights.synced);
                    return;
                }
            }

            submit_uptime_proof();
        });
    } else {
        // reset the interval so that we're ready when we register, OR if we get deregistered this
        // primes us up for re-registration in the same session
        m_check_uptime_proof_interval.reset();
    }
}
//-----------------------------------------------------------------------------------------------
bool core::drive_reader_quorum_cop() {
    // Shared per-host chain reader only (opposite of the writer, which drives the cop through the
    // normal block_add hook). Feed the cop each newly committed block so it pools this node's
    // checkpoint/obligation votes; the caller then broadcasts them immediately.
    if (!(blockchain.has_db() && blockchain.db().is_read_only()))
        return false;

    // The service node list was rewound after a writer reorg: detach the cop to the same height so
    // it is fed the replacement blocks.
    if (auto rewound = blockchain.take_readonly_rewind_height()) {
        m_quorum_cop.blockchain_detached(*rewound + 1, true);
        if (m_quorum_cop_readonly_height > *rewound)
            m_quorum_cop_readonly_height = *rewound;
    }

    // Only advance as far as the service node list has already been folded forward by
    // refresh_sn_list_readonly, so every quorum the cop looks up for these blocks is available.
    uint64_t sn_height = service_node_list.height();
    if (m_quorum_cop_readonly_height == 0) {
        // First call: start at the current tip so we only drive blocks arriving from now on; the cop
        // self-bounds its own vote window, so replaying the whole chain would be wasted work.
        m_quorum_cop_readonly_height = sn_height;
        return false;
    }

    bool advanced = false;
    for (uint64_t h = m_quorum_cop_readonly_height + 1; h <= sn_height; h++) {
        block blk;
        try {
            blk = blockchain.db().get_block_from_height(h);
        } catch (const std::exception& e) {
            log::warning(
                    logcat,
                    "Shared-chain reader: could not read block {} to drive the quorum cop: {}",
                    h,
                    e.what());
            return advanced;  // relay what we pooled; retry the rest on the next idle pass
        }
        std::vector<transaction> txs;
        std::unordered_set<crypto::hash> missed;
        if (!blockchain.get_transactions(blk.tx_hashes, txs, &missed) || !missed.empty())
            return advanced;  // transactions not available yet; retry next idle pass
        m_quorum_cop.block_add(blk, txs);
        m_quorum_cop_readonly_height = h;
        advanced = true;
    }
    return advanced;
}
//-----------------------------------------------------------------------------------------------
bool core::on_idle() {
    ZoneScoped;
    if (!m_starter_message_showed) {
        std::string main_message;
        if (m_offline)
            main_message =
                    "The daemon is running offline and will not attempt to sync to the Session "
                    "network.";
        else
            main_message =
                    "The daemon will start synchronizing with the network. This may take a long "
                    "time to complete.";
        log::info(
                globallogcat,
                fg(fmt::terminal_color::yellow),
                R"(
**********************************************************************
{}

You can set the level of process detailization through "set_log <level|categories>" command,
where <level> is between 0 (no details) and 4 (very verbose), or custom category based levels (eg, *:WARNING).

Use the "help" command to see the list of available commands.
Use "help <command>" to see a command's documentation.
**********************************************************************
)",
                main_message);
        m_starter_message_showed = true;
    }

    // A shared per-host chain reader opens the DB read-only. The mempool lives in that shared DB and
    // is owned by the writer, so a reader neither relays it (relay updates each tx's last_relayed
    // bookkeeping, a write) nor runs its on_idle maintenance.
    const bool db_read_only = blockchain.has_db() && blockchain.db().is_read_only();
    if (!db_read_only)
        m_txpool_auto_relayer.do_call([this] { return relay_txpool_transactions(); });
    m_service_node_vote_relayer.do_call([this] { return relay_service_node_votes(); });
    m_check_disk_space_interval.do_call([this] { return check_disk_space(); });
    m_sn_proof_cleanup_interval.do_call([&snl = service_node_list] {
        snl.cleanup_proofs();
        return true;
    });
    // store() persists derived SNL state and must only run on the writer; the reader keeps its
    // state current via refresh-to-tip instead.
    if (!db_read_only) {
        m_sn_archive_state_interval.do_call([&snl = service_node_list] {
            snl.store();
            return true;
        });
        // Shared per-host chain writer: persist the recent SN state often so a read-only reader on
        // this host always loads from a recent blob and only replays a small gap to the tip. This
        // runs only on a flagged writer, so ordinary daemons keep their 6-day store cadence.
        if (m_shared_chain_writer) {
            m_sn_writer_store_interval.do_call([&snl = service_node_list] {
                snl.store();
                return true;
            });
            // Writer-side auto-heal self-audit (P1): pick up a diverged reader's marker (or run a
            // bounded tip self-audit) and, on a Branch B divergence, re-serialise + bump the epoch.
            m_sn_writer_selfverify_interval.do_call([this] { return writer_sn_state_self_audit(); });
            // Renew the writer lease and heartbeat the self-fence watchdog. Because this runs on the
            // core idle loop, a stalled main loop stops heartbeating and the watchdog fences the
            // writer; a healthy loop keeps the lease fresh for readers to observe.
            if (m_writer_lock || m_fence_watchdog)
                m_writer_lease_interval.do_call([this] {
                    // TEST-ONLY fault injection (--shared-chain-debug-stall-secs, hidden, default
                    // off): after the given uptime, stop renewing the lease and heartbeating the
                    // watchdog to simulate a stalled writer main loop. The watchdog thread, which is
                    // unaffected, then self-fences and exits the process. Used by the single-host
                    // failover soak to exercise the stall case; a no-op in normal operation.
                    if (m_shared_chain_debug_stall_secs > 0 &&
                        static_cast<uint64_t>(time(nullptr) - get_start_time()) >=
                                m_shared_chain_debug_stall_secs) {
                        if (!m_shared_chain_debug_stalled) {
                            log::warning(
                                    globallogcat,
                                    "DEBUG: shared-chain writer ceasing heartbeats to simulate a "
                                    "stall (self-fence expected)");
                            m_shared_chain_debug_stalled = true;
                        }
                        return true;  // skip renew + heartbeat
                    }
                    if (m_writer_lock)
                        m_writer_lock->renew();
                    if (m_fence_watchdog)
                        m_fence_watchdog->heartbeat();
                    return true;
                });
            // A PROMOTED (failover) writer steps down when the designated writer returns and asks for
            // the lock back: release the lock and exit now, so this node's own (reader) service unit
            // restarts it read-only and leadership passes to the designated writer with no manual
            // step. A designated writer never does this (m_is_promoted_writer is false for it).
            if (m_is_promoted_writer)
                m_reclaim_check_interval.do_call([this] {
                    auto req = shared_chain::read_reclaim_request(m_writer_lock_path.parent_path());
                    if (req && shared_chain::reclaim_request_live(*req)) {
                        log::warning(
                                globallogcat,
                                "Shared per-host chain: designated writer (pid {}) is reclaiming "
                                "leadership; this promoted writer is stepping down to a read-only "
                                "reader now.",
                                req->pid);
                        // The kernel frees the lock once the process is gone; releasing it
                        // first would let the next writer start while this one still runs.
                        oxen::log::flush();
                        std::_Exit(71);
                    }
                    return true;
                });
        }
    } else {
        // Shared per-host chain reader: follow the writer by replaying its newly committed blocks
        // into the in-memory service node list, read-only. Keeps get_service_nodes and quorum/Pulse
        // reads current instead of frozen at the last persisted blob.
        m_sn_reader_refresh_interval.do_call([this] { return blockchain.refresh_sn_list_readonly(); });
        if (blockchain.readonly_state_lost()) {
            log::error(
                    globallogcat,
                    "Shared per-host chain reader: service node state is not on the writer's chain "
                    "and cannot be rewound; exiting so the service restarts and reloads it");
            oxen::log::flush();
            std::_Exit(72);
        }

        // Writer-side auto-heal (P1), reader half. First poll the SN-state epoch sidecar: when the
        // writer bumps it after a validated Branch B heal, reload the clean blob so our divergence
        // clears. Then, if we are (still) diverged, (re-)drop a marker naming the height so the writer
        // can self-verify and decide the heal branch.
        //
        // Re-arm on marker absence, not a one-shot latch: the writer consumes (deletes) the marker on
        // every path it handles, including the Branch A (poison) and rate-limited paths that do NOT
        // bump the epoch. A reader that latched a single drop would then never re-signal a fresh
        // divergence and would stay stuck until a daemon restart. A short throttle keeps a poisoned
        // (Branch A) host from write/clear thrashing on every idle tick.
        m_sn_epoch_poll_interval.do_call([this] {
            auto e = shared_chain::read_sn_state_epoch(m_writer_lock_path.parent_path());
            if (e && *e > m_loaded_sn_state_epoch) {
                log::info(
                        globallogcat,
                        "Shared per-host chain SN-state epoch bumped {}->{}; reloading blob.",
                        m_loaded_sn_state_epoch,
                        *e);
                service_node_list.reload_from_blob();
                m_loaded_sn_state_epoch = *e;
            }
            return true;
        });
        if (service_node_list.sn_state_diverged()) {
            static constexpr auto SN_DIVERGED_MARKER_MIN_REDROP_INTERVAL = 30s;
            const auto chain_dir = m_writer_lock_path.parent_path();
            const auto now = std::chrono::steady_clock::now();
            const bool marker_pending =
                    shared_chain::read_diverged_marker(chain_dir).has_value();
            const bool throttle_elapsed =
                    m_last_diverged_marker_drop.time_since_epoch().count() == 0 ||
                    now - m_last_diverged_marker_drop >= SN_DIVERGED_MARKER_MIN_REDROP_INTERVAL;
            if (!marker_pending && throttle_elapsed) {
                shared_chain::write_diverged_marker(
                        chain_dir,
                        {service_node_list.sn_state_diverged_height(), m_loaded_sn_state_epoch});
                m_last_diverged_marker_drop = now;
                log::warning(
                        globallogcat,
                        "Shared per-host chain reader dropped an SN-state diverged marker at height "
                        "{} (epoch {}) for the writer to self-verify.",
                        service_node_list.sn_state_diverged_height(),
                        m_loaded_sn_state_epoch);
            }
        }

        // Drive the quorum cop over the reader's newly committed blocks so it generates this node's
        // checkpoint and obligation votes. A reader never runs the block_add hook that drives the cop
        // on a writer, so without this it never votes and is temporarily decommissioned for Missed
        // Checkpoints once it is drawn into a checkpointing quorum. No-op until a new block has been
        // folded into the SN list.
        //
        // Relay the freshly pooled votes right away, mirroring the writer's add_new_block() path
        // (which relays on every committed block). A reader ingests no blocks over p2p, so it has no
        // add_new_block relay trigger; without this immediate relay its checkpoint vote waits for the
        // 2-minute periodic relayer (m_service_node_vote_relayer), which can fall outside the
        // checkpoint's collection window (checkpoints form every CHECKPOINT_INTERVAL blocks) and leave
        // the reader decommissioned for Missed Checkpoints even though it voted on time.
        drive_reader_quorum_cop();
        // Relay every idle tick, not only when the cop advanced over a new block. relay_service_node_votes
        // is a no-op when nothing is relayable (all votes sent within TIME_BETWEEN_RELAY), so this is cheap;
        // its purpose is to retry a vote that a previous relay could not deliver (no synced peer at that
        // instant) on the next ~1s idle pass, instead of waiting for the next block or the 2-min relayer.
        relay_service_node_votes();

        // Reload the in-memory sorted mempool from the shared txpool so that if this reader is drawn
        // as the Pulse block producer it assembles the template from the writer's current pool rather
        // than the snapshot taken at startup.
        m_txpool_reader_refresh_interval.do_call([this] { return mempool.refresh_readonly(); });

        // Promotion: once the startup grace has elapsed, poll the writer lock and re-exec into
        // writer mode if the writer is gone and the lock can be taken (step 3 of the failover
        // design). try_promote never returns on a successful promotion.
        if (m_shared_chain_promote &&
            std::chrono::steady_clock::now() >= m_promote_grace_until)
            m_promote_poll_interval.do_call([this] { return try_promote(); });
    }

    std::chrono::seconds lifetime{time(nullptr) - get_start_time()};
    if (m_service_node &&
        lifetime > get_net_config().UPTIME_PROOF_STARTUP_DELAY)  // Give us some time to connect to
                                                                 // peers before sending uptimes
    {
        do_uptime_proof_call();
    }

    // Pruning rewrites the chain DB; skip it entirely on a read-only shared-chain reader (it would
    // otherwise throw EACCES on every interval tick). The writer owns pruning.
    if (!db_read_only)
        m_blockchain_pruning_interval.do_call(
                [this] { return blockchain.update_blockchain_pruning(); });
    miner.on_idle();
    mempool.on_idle();

#ifdef ENABLE_SYSTEMD
    m_systemd_notify_interval.do_call(
            [this] { sd_notify(0, ("WATCHDOG=1\nSTATUS=" + get_status_string()).c_str()); });
#endif

    return true;
}
//-----------------------------------------------------------------------------------------------
bool core::check_disk_space() {
    uint64_t free_space = get_free_space();
    if (free_space < 1ull * 1024 * 1024 * 1024)  // 1 GB
        log::warning(
                logcat,
                fg(fmt::terminal_color::red),
                "Free space is below 1 GB on {}",
                m_config_folder);
    return true;
}
//-----------------------------------------------------------------------------------------------
void core::flush_bad_txs_cache() {
    bad_semantics_txes_lock.lock();
    for (int idx = 0; idx < 2; ++idx)
        bad_semantics_txes[idx].clear();
    bad_semantics_txes_lock.unlock();
}
//-----------------------------------------------------------------------------------------------
void core::flush_invalid_blocks() {
    blockchain.flush_invalid_blocks();
}
//-----------------------------------------------------------------------------------------------
void core::set_target_blockchain_height(uint64_t target_blockchain_height) {
    m_target_blockchain_height = target_blockchain_height;
}
//-----------------------------------------------------------------------------------------------
uint64_t core::get_target_blockchain_height() const {
    return m_target_blockchain_height;
}
//-----------------------------------------------------------------------------------------------
uint64_t core::get_free_space() const {
    return fs::space(m_config_folder).available;
}
//-----------------------------------------------------------------------------------------------
void core::bls_rewards_request(
        const eth::address& address,
        uint64_t height,
        std::function<void(std::shared_ptr<const eth::bls_rewards_response>)> callback) {
    m_bls_aggregator->rewards_request(address, height, std::move(callback));
}
//-----------------------------------------------------------------------------------------------
void core::bls_exit_liquidation_request(
        const std::variant<crypto::public_key, eth::bls_public_key>& pubkey,
        bool liquidate,
        std::function<void(std::shared_ptr<const eth::bls_exit_liquidation_response>)> callback) {
    m_bls_aggregator->exit_liquidation_request(
            pubkey,
            liquidate ? eth::bls_exit_type::liquidate : eth::bls_exit_type::normal,
            std::move(callback));
}
//-----------------------------------------------------------------------------------------------
eth::bls_registration_response core::bls_registration(const eth::address& address) const {
    const auto& keys = get_service_keys();
    auto resp = m_bls_aggregator->registration(address, keys.pub);

    service_nodes::registration_details reg{};
    reg.service_node_pubkey = keys.pub;
    reg.bls_pubkey = keys.pub_bls;

    // If we're constructing a BLS registration then dual keys should have been unified in our own
    // keys:
    assert(tools::view_guts(keys.pub) == tools::view_guts(keys.pub_ed25519));

    auto reg_msg = get_eth_registration_message_for_signing(reg);
    crypto_sign_ed25519_detached(
            resp.ed_signature.data(),
            nullptr,
            reg_msg.data(),
            reg_msg.size(),
            keys.key_ed25519.data());

    return resp;
}
//-----------------------------------------------------------------------------------------------
bool core::add_service_node_vote(
        const service_nodes::quorum_vote_t& vote, vote_verification_context& vvc) {
    return m_quorum_cop.handle_vote(vote, vvc);
}
//-----------------------------------------------------------------------------------------------
std::time_t core::get_start_time() const {
    return start_time;
}
//-----------------------------------------------------------------------------------------------
void core::graceful_exit() {
    raise(SIGTERM);
}
}  // namespace cryptonote
