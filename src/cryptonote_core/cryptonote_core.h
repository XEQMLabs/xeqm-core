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

#pragma once

#include <oxenmq/oxenmq.h>

#include <boost/program_options/options_description.hpp>
#include <boost/program_options/variables_map.hpp>
#include <chrono>
#include <ctime>
#include <future>
#include <mutex>

#include "blockchain.h"
#include "bls/bls_aggregator.h"
#include "common/command_line.h"
#include "common/exception.h"
#include "crypto/crypto.h"
#include "crypto/eth.h"
#include "crypto/hash.h"
#include "cryptonote_basic/connection_context.h"
#include "cryptonote_basic/hardfork.h"
#include "cryptonote_basic/miner.h"
#include "cryptonote_protocol/cryptonote_protocol_handler_common.h"
#include "cryptonote_protocol/quorumnet.h"
#include "epee/storages/portable_storage_template_helper.h"
#include "epee/warnings.h"
#include "pulse.h"
#include "service_node_list.h"
#include "service_node_quorum_cop.h"
#include "service_node_voting.h"
#include "shared_chain_lock.h"
#include "tx_pool.h"
PUSH_WARNINGS
DISABLE_VS_WARNINGS(4355)

namespace cryptonote {
struct test_options {
    std::vector<hard_fork> hard_forks;
    size_t long_term_block_weight_window;
};

extern const command_line::arg_descriptor<std::string> arg_data_dir;
extern const command_line::arg_descriptor<difficulty_type> arg_fixed_difficulty;
extern const command_line::arg_flag arg_dev_allow_local;
extern const command_line::arg_flag arg_offline;
extern const command_line::arg_descriptor<size_t> arg_block_download_max_size;

// Function pointers that are set to throwing stubs and get replaced by the actual functions in
// cryptonote_protocol/quorumnet.cpp's quorumnet::init_core_callbacks().  This indirection is here
// so that core doesn't need to link against cryptonote_protocol (plus everything it depends on).

// Initializes quorumnet state (for service nodes only).  This is called after the OxenMQ object
// has been set up but before it starts listening.  Return an opaque pointer (void *) that gets
// passed into all the other callbacks below so that the callbacks can recast it into whatever it
// should be.
using quorumnet_new_proc = void*(core& core, pulse::pulse pulse);
// Initializes quorumnet; unlike `quorumnet_new_proc` this needs to be called for all nodes, not
// just service nodes.  The second argument should be the `quorumnet_new` return value if a
// service node, nullptr if not.
using quorumnet_init_proc = void(core& core, void* self);
// Destroys the quorumnet state; called on shutdown *after* the OxenMQ object has been destroyed.
// Should destroy the state object and set the pointer reference to nullptr.
using quorumnet_delete_proc = void(void*& self);
// Relays votes via quorumnet.
using quorumnet_relay_obligation_votes_proc =
        void(void* self, const std::vector<service_nodes::quorum_vote_t>& votes);
// Relays checkpoint votes via quorumnet (read-only shared-chain readers only; see
// core::relay_service_node_votes).  A recipient re-floods them into p2p so the obligations
// observers that record checkpoint participation receive them.
using quorumnet_relay_checkpoint_votes_proc =
        void(void* self, const std::vector<service_nodes::quorum_vote_t>& votes);
// Sends a blink tx to the current blink quorum, returns a future that can be used to wait for the
// result.
using quorumnet_send_blink_proc =
        std::future<std::pair<blink_result, std::string>>(core& core, const std::string& tx_blob);

// Relay a Pulse message to members specified in the quorum excluding the originating message owner.
using quorumnet_pulse_relay_message_to_quorum_proc = void(
        void*, pulse::message const& msg, service_nodes::quorum const& quorum, bool block_producer);

// Function pointer that we invoke when the mempool has changed; this gets set during
// rpc/http_server.cpp's init_options().
extern void (*long_poll_trigger)(tx_memory_pool& pool);

extern quorumnet_new_proc* quorumnet_new;
extern quorumnet_init_proc* quorumnet_init;
extern quorumnet_delete_proc* quorumnet_delete;
extern quorumnet_relay_obligation_votes_proc* quorumnet_relay_obligation_votes;
extern quorumnet_relay_checkpoint_votes_proc* quorumnet_relay_checkpoint_votes;
extern quorumnet_send_blink_proc* quorumnet_send_blink;

extern quorumnet_pulse_relay_message_to_quorum_proc* quorumnet_pulse_relay_message_to_quorum;

/************************************************************************/
/*                                                                      */
/************************************************************************/

/**
 * @brief handles core cryptonote functionality
 *
 * This class coordinates cryptonote functionality including, but not
 * limited to, communication among the Blockchain, the transaction pool,
 * any miners, and the network.
 */
class core final {
  public:
    /**
     * @brief constructor
     *
     * sets member variables into a usable state
     *
     * @param pprotocol pre-constructed protocol object to store and use
     */
    core();

    // Non-copyable:
    core(const core&) = delete;
    core& operator=(const core&) = delete;

    /**
     * @brief calls various idle routines
     *
     * @note see miner::on_idle and tx_memory_pool::on_idle
     *
     * @return true
     */
    bool on_idle();

    /**
     * @brief handles an incoming uptime proof that is encoded using B-encoding
     *
     * Parses an incoming uptime proof
     *
     * @return true if we haven't seen it before and thus need to relay.
     */
    bool handle_uptime_proof(
            const NOTIFY_BTENCODED_UPTIME_PROOF::request& proof,
            bool& my_uptime_proof_confirmation);

    /**
     * @brief handles an incoming transaction
     *
     * Parses an incoming transaction and, if nothing is obviously wrong,
     * passes it along to the transaction pool
     *
     * @param tx_blob the tx to handle
     * @param tvc metadata about the transaction's validity
     * @param opts tx pool options for accepting this tx
     *
     * @return true if the transaction was accepted (or already exists), false otherwise
     */
    bool handle_incoming_tx(
            const std::string& tx_blob, tx_verification_context& tvc, const tx_pool_options& opts);

    /// Returns an RAII unique lock holding the incoming tx mutex.
    auto incoming_tx_lock() { return std::unique_lock{m_incoming_tx_lock}; }

    /**
     * @brief parses a list of incoming transactions
     *
     * Parses incoming transactions and checks them for structural validity and whether they are
     * already seen.  The result is intended to be passed onto handle_parsed_txs (possibly with a
     * remove_conflicting_txs() first).
     *
     * m_incoming_tx_lock must already be held (i.e. via incoming_tx_lock()), and should be held
     * until the returned value is passed on to handle_parsed_txs.
     *
     * @param tx_blobs the txs to parse.  References to these blobs are stored inside the returned
     * vector: THE CALLER MUST ENSURE THE BLOBS PERSIST UNTIL THE RETURNED VECTOR IS PASSED OFF TO
     * HANDLE_INCOMING_TXS()!
     *
     * @return vector of tx_verification_batch_info structs for the given transactions.
     */
    std::vector<cryptonote::tx_verification_batch_info> parse_incoming_txs(
            const std::vector<std::string>& tx_blobs, const tx_pool_options& opts);

    /**
     * @brief handles parsed incoming transactions
     *
     * Takes parsed incoming tx info (as returned by parse_incoming_txs) and attempts to insert any
     * valid, not-already-seen transactions into the mempool.  Returns the indices of any
     * transactions that failed insertion.
     *
     * m_incoming_tx_lock should already be held (i.e. via incoming_tx_lock()) from before the call
     * to parse_incoming_txs.
     *
     * @param tx_info the parsed transaction information to insert; transactions that have already
     * been detected as failed (`!info.result`) are not inserted but still treated as failures for
     * the return value.  Already existing txs (`info.already_have`) are ignored without triggering
     * a failure return.  `tvc` subelements in this vector are updated when insertion into the pool
     * is attempted (see tx_memory_pool::add_tx).
     *
     * @param opts tx pool options for accepting these transactions
     *
     * @param blink_rollback_height pointer to a uint64_t value to set to a rollback height *if*
     * one of the incoming transactions is tagged as a blink tx and that tx conflicts with a
     * recently mined, but not yet immutable block.  *Required* for blink handling (of tx_info
     * values with `.approved_blink` set) to be done.
     *
     * @return false if any transactions failed verification, true otherwise.  (To determine which
     * ones failed check the `tvc` values).
     */
    bool handle_parsed_txs(
            std::vector<tx_verification_batch_info>& parsed_txs,
            const tx_pool_options& opts,
            uint64_t* blink_rollback_height = nullptr);

    /**
     * Wrapper that does a parse + handle when nothing is needed between the parsing the handling.
     *
     * Both operations are performed under the required incoming transaction lock.
     *
     * @param tx_blobs see parse_incoming_txs
     * @param opts tx pool options for accepting these transactions
     *
     * @return vector of parsed transactions information with individual transactions results
     * available via the .tvc element members.
     */
    std::vector<tx_verification_batch_info> handle_incoming_txs(
            const std::vector<std::string>& tx_blobs, const tx_pool_options& opts);

    /**
     * @brief parses and filters received blink transaction signatures
     *
     * This takes a vector of blink transaction metadata (typically from a p2p peer) and returns a
     * vector of blink_txs with signatures applied for any transactions that do not already have
     * stored blink signatures and can have applicable blink signatures (i.e. not in an immutable
     * mined block).
     *
     * Note that this does not require that enough valid signatures are present: the caller should
     * check `->approved()` on the return blinks to validate blink with valid signature sets.
     *
     * @param blinks vector of serializable_blink_metadata
     *
     * @return pair: `.first` is a vector of blink_tx shared pointers of any blink info that isn't
     * already stored and isn't for a known, immutable transaction.  `.second` is an unordered_set
     * of unknown (i.e.  neither on the chain or in the pool) transaction hashes.  Returns empty
     * containers if blinks are not yet enabled on the blockchain.
     */
    std::pair<std::vector<std::shared_ptr<blink_tx>>, std::unordered_set<crypto::hash>>
    parse_incoming_blinks(const std::vector<serializable_blink_metadata>& blinks);

    /**
     * @brief adds incoming blinks into the blink pool.
     *
     * This is for use with mempool txes or txes in recently mined blocks, though this is not
     * checked.  In the given input, only blinks with `approved()` status will be added; any
     * without full approval will be skipped.  Any blinks that are already stored will also be
     * skipped.  Typically this is used after `parse_incoming_blinks`.
     *
     * @param blinks vector of blinks, typically from parse_incoming_blinks.
     *
     * @return the number of blinks that were added.  Note that 0 is *not* an error value: it is
     * possible for no blinks to be added if all already exist.
     */
    int add_blinks(const std::vector<std::shared_ptr<blink_tx>>& blinks);

    /**
     * @brief handles an incoming blink transaction by dispatching it to the service node network
     * via quorumnet.  If this node is not a service node this will start up quorumnet in
     * remote-only mode the first time it is called.
     *
     * @param tx_blob the transaction data
     *
     * @returns a pair of a blink result value: rejected, accepted, or timeout; and a rejection
     * reason as returned by one of the blink quorum nodes.
     */
    std::future<std::pair<blink_result, std::string>> handle_blink_tx(const std::string& tx_blob);

    /**
     * @brief handles an incoming block
     *
     * periodic update to checkpoints is triggered here
     * Attempts to add the block to the Blockchain and, on success,
     * optionally updates the miner's block template.
     *
     * @param block_blob the block to be added
     * @param block the block to be added, or NULL
     * @param bvc return-by-reference metadata context about the block's validity
     * @param update_miner_blocktemplate whether or not to update the miner's block template
     *
     * @return false if loading new checkpoints fails, or the block is not
     * added, otherwise true
     */
    bool handle_incoming_block(
            const std::string& block_blob,
            const block* b,
            block_verification_context& bvc,
            checkpoint_t* checkpoint,
            bool update_miner_blocktemplate = true);

    /**
     * @copydoc Blockchain::prepare_handle_incoming_blocks
     *
     * @note see Blockchain::prepare_handle_incoming_blocks
     */
    bool prepare_handle_incoming_blocks(
            const std::vector<block_complete_entry>& blocks_entry, std::vector<block>& blocks);

    /**
     * @copydoc Blockchain::cleanup_handle_incoming_blocks
     *
     * @note see Blockchain::cleanup_handle_incoming_blocks
     */
    bool cleanup_handle_incoming_blocks(bool force_sync = false);

    /// Called (from service_node_quorum_cop) to tell quorumnet that it need to refresh its list of
    /// active SNs.
    void update_omq_sns();

    /**
     * @brief get the cryptonote protocol instance
     *
     * @return the instance
     */
    i_cryptonote_protocol* get_protocol() { return m_pprotocol; }

    /**
     * @brief stores and relays a block found by a miner
     *
     * Updates the miner's target block, attempts to store the found
     * block in Blockchain, and -- on success -- relays that block to
     * the network.
     *
     * @param b the block found
     * @param bvc returns the block verification flags
     *
     * @return true if the block was added to the main chain, otherwise false
     */
    bool handle_block_found(block& b, block_verification_context& bvc);

    // HF22 fallback signer (--fallback-signer-key-file / --fallback-signer-delay-rounds; the
    // old --fallback-miner-* names are still accepted as deprecated aliases)
    bool load_fallback_miner_key(const fs::path& path);
    bool fallback_miner_may_produce(const block& b);

    // Pulse-recovery: emit the authorized, signature-based (PoW-free) fallback block the moment it
    // is due. Runs on a 1s OMQ timer, registered only when a fallback miner key is loaded.
    void try_produce_fallback_block();

    /**
     * @brief called when a transaction is relayed; return the hash of the parsed tx, or null hash
     * on parse failure.
     */
    crypto::hash on_transaction_relayed(const std::string& tx);

    /**
     * @brief adds command line options to the given options set
     *
     * As of now, there are no command line options specific to core,
     * so this function simply returns.
     *
     * @param desc return-by-reference the command line options set to add to
     */
    static void init_options(boost::program_options::options_description& desc);

    /**
     * @brief records the process argv for a later shared per-host chain promotion re-exec.
     *
     * A read-only reader that promotes to writer re-execs its own binary with the writer
     * arguments (see try_promote). It needs the original command line to rebuild, so main()
     * hands it over once at startup. No-op/safe to omit when promotion is not used.
     */
    static void set_process_argv(int argc, char const* const* argv);

    /**
     * @brief initializes the core as needed
     *
     * This function initializes the transaction pool, the Blockchain, and
     * a miner instance with parameters given on the command line (or defaults)
     *
     * @param vm command line parameters
     * @param test_options configuration options for testing
     * @param get_checkpoints if set, will be called to get checkpoints data, must return
     * checkpoints data pointer and size or nullptr if there ain't any checkpoints for specific
     * network type
     * @param abort optional atomic<bool> that will be checked periodically during potentially long
     * sections of initialization (most notably: service node state/ons/reward rescanning) to
     * allowing abort initialization.
     *
     * @return false if one of the init steps fails, otherwise true
     */
    bool init(
            const boost::program_options::variables_map& vm,
            const test_options* test_options = NULL,
            const GetCheckpointsCallback& get_checkpoints = nullptr,
            const std::atomic<bool>* abort = nullptr);

    /**
     * @brief performs safe shutdown steps for core and core components
     *
     * Uninitializes the miner instance, oxenmq, transaction pool, and Blockchain
     */
    void deinit();

    /**
     * @brief sets to drop blocks downloaded (for testing)
     */
    void test_drop_download();

    /**
     * @brief sets to drop blocks downloaded below a certain height
     *
     * @param height height below which to drop blocks
     */
    void test_drop_download_height(uint64_t height);

    /**
     * @brief gets whether or not to drop blocks (for testing)
     *
     * @return whether or not to drop blocks
     */
    bool get_test_drop_download() const;

    /**
     * @brief gets whether or not to drop blocks
     *
     * If the current blockchain height <= our block drop threshold
     * and test drop blocks is set, return true
     *
     * @return see above
     */
    bool get_test_drop_download_height() const;

    // Returns a bool on whether the service node is currently active
    bool is_active_sn() const;

    // Returns the service nodes info
    std::shared_ptr<const service_nodes::service_node_info> get_my_sn_info() const;

    /**
     * Returns a short daemon status summary string.  Used when built with systemd support and
     * running as a Type=notify daemon.
     */
    std::string get_status_string() const;

    /**
     * @brief set the pointer to the cryptonote protocol object to use
     *
     * @param pprotocol the pointer to set ours as
     */
    void set_cryptonote_protocol(i_cryptonote_protocol* pprotocol);

    /// Returns true if we have a configured L2 tracking object.  This will always be true for
    /// service nodes, but non-service node code should check this before attempting to access
    /// `l2_tracker()`.
    bool have_l2_tracker() const { return static_cast<bool>(m_l2_tracker); }

    /// Returns a reference to the Ethereum L2 tracking object
    eth::L2Tracker& l2_tracker() { return *m_l2_tracker; }

    /// Returns a reference to the OxenMQ object.  Must not be called before init(), and should not
    /// be used for any omq communication until after start_oxenmq() has been called.
    oxenmq::OxenMQ& omq() { return *m_omq; }

    /**
     * @copydoc miner::on_synchronized
     *
     * @note see miner::on_synchronized
     */
    void on_synchronized();

    /**
     * @copydoc Blockchain::safesyncmode
     *
     * 2note see Blockchain::safesyncmode
     */
    void safesyncmode(const bool onoff);

    /**
     * @brief sets the target blockchain height
     *
     * @param target_blockchain_height the height to set
     */
    void set_target_blockchain_height(uint64_t target_blockchain_height);

    /**
     * @brief gets the target blockchain height
     *
     * @param target_blockchain_height the target height
     */
    uint64_t get_target_blockchain_height() const;

    /**
     * @brief gets start_time
     *
     */
    std::time_t get_start_time() const;

    /**
     * @brief tells the Blockchain to update its checkpoints
     *
     * This function will check if enough time has passed since the last
     * time checkpoints were updated and tell the Blockchain to update
     * its checkpoints if it is time.  If updating checkpoints fails,
     * the daemon is told to shut down.
     *
     * @note see Blockchain::update_checkpoints_from_json_file()
     */
    bool update_checkpoints_from_json_file();

    /**
     * @brief tells the daemon to wind down operations and stop running
     *
     * Currently this function raises SIGTERM, allowing the installed signal
     * handlers to do the actual stopping.
     */
    void graceful_exit();

    /**
     * @brief stops the daemon running
     *
     * @note see graceful_exit()
     */
    void stop();

    /**
     * @copydoc Blockchain::have_tx_keyimg_as_spent
     *
     * @note see Blockchain::have_tx_keyimg_as_spent
     */
    bool is_key_image_spent(const crypto::key_image& key_im) const;

    /**
     * @brief check if multiple key images are spent
     *
     * plural version of is_key_image_spent()
     *
     * @param key_im list of key images to check
     * @param spent return-by-reference result for each image checked
     *
     * @return true
     */
    bool are_key_images_spent(
            const std::vector<crypto::key_image>& key_im, std::vector<bool>& spent) const;

    /**
     * @brief check if multiple key images are spent in the transaction pool
     *
     * @param key_im list of key images to check
     * @param spent return-by-reference result for each image checked
     *
     * @return true
     */
    bool are_key_images_spent_in_pool(
            const std::vector<crypto::key_image>& key_im, std::vector<bool>& spent) const;

    /**
     * @brief get the number of blocks to sync in one go
     *
     * @return the number of blocks to sync in one go
     */
    size_t get_block_sync_size(uint64_t height) const;

    /**
     * @brief get the sum of coinbase tx amounts between blocks
     *
     * @param start_offset the height to start counting from
     * @param count the number of blocks to include
     *
     * When requesting from the beginning of the chain (i.e. with `start_offset=0` and count >=
     * current height) the first thread to call this will take a very long time; during this
     * initial calculation any other threads that attempt to make a similar request will fail
     * immediately (getting back std::nullopt) until the first thread to calculate it has finished,
     * after which we use the cached value and only calculate for the last few blocks.
     *
     * @return optional tuple of: coin emissions, total fees, and total burned coins in the
     * requested range.  The optional value will be empty only if requesting the full chain *and*
     * another thread is already calculating it.
     */
    std::optional<std::tuple<int64_t, int64_t, int64_t>> get_coinbase_tx_sum(
            uint64_t start_offset, size_t count);

    /**
     * @brief get the network type we're on
     *
     * @return which network are we on?
     */
    network_type get_nettype() const { return m_nettype; };

    /**
     * Returns the config settings for the network we are on.
     */
    constexpr const network_config& get_net_config() const { return get_config(m_nettype); }

    /**
     * @brief get whether transaction relay should be padded
     *
     * @return whether transaction relay should be padded
     */
    bool pad_transactions() const { return m_pad_transactions; }

    /**
     * @brief get free disk space on the blockchain partition
     *
     * @return free space in bytes
     */
    uint64_t get_free_space() const;

    /**
     * @brief get whether the core is running offline
     *
     * @return whether the core is running offline
     */
    bool offline() const { return m_offline; }

    /**
     * @brief how many recent blocks of bodies/transactions this node is configured to keep
     *
     * @return the parsed --history value in blocks, or 0 for a full node (keep everything)
     */
    uint64_t history() const { return m_history; }

    // Initiates an asynchronous rewards signing request to the network's nodes and returns
    // immediately.  `callback` gets invoked once the requests are finished.
    void bls_rewards_request(
            const eth::address& address,
            uint64_t height,
            std::function<void(std::shared_ptr<const eth::bls_rewards_response>)> callback);

    // Initiates an asynchronous exit or liquidation signing request to the network's nodes and
    // returns immediately.  `callback` gets invoked once the requests are finished.
    void bls_exit_liquidation_request(
            const std::variant<crypto::public_key, eth::bls_public_key>& pubkey,
            bool liquidate,
            std::function<void(std::shared_ptr<const eth::bls_exit_liquidation_response>)>
                    callback);

    eth::bls_registration_response bls_registration(const eth::address& ethereum_address) const;

    /**
     * @brief Add a service node vote
     *
     * @param vote The vote for deregistering a service node.

     * @return
     */
    bool add_service_node_vote(
            const service_nodes::quorum_vote_t& vote, vote_verification_context& vvc);

    using service_keys = service_nodes::service_node_keys;

    /**
     * @brief Returns true if this node is operating in service node mode.
     *
     * Note that this does not mean the node is currently a registered service node, only that it
     * is capable of performing service node duties if a registration hits the network.
     */
    bool service_node() const { return m_service_node; }

    /**
     * @brief Get the service keys for this node.
     *
     * Note that these exists even if the node is not currently operating as a service node as they
     * can be used for services other than service nodes (e.g. authenticated public RPC).
     *
     * @return reference to service keys.
     */
    const service_keys& get_service_keys() const { return m_service_keys; }

    /**
     * @brief attempts to submit an uptime proof to the network, if this is running in service node
     * mode
     *
     * @return true
     */
    bool submit_uptime_proof();

    /** Called to signal that a significant service node application ping has arrived (either the
     * first, or the first after a long time).  This triggers a check and attempt to send an uptime
     * proof soon (i.e. at the next idle loop).
     */
    void reset_proof_interval();

    /**
     * @brief attempt to relay the pooled checkpoint votes
     *
     * @return true, necessary for binding this function to a periodic invoker
     */
    bool relay_service_node_votes();

    /// Drive the quorum cop over a read-only reader's newly committed blocks so it generates and
    /// pools this node's checkpoint/obligation votes (mirrors the writer's block_add hook path).
    /// No-op on a writer or an independent node. Returns true if it advanced over at least one new
    /// block (so the caller should relay the freshly pooled votes without waiting for the periodic
    /// relayer); false if there was nothing new or this is not a reader.
    bool drive_reader_quorum_cop();

    /**
     * @brief sets the given votes to relayed; generally called automatically when
     * relay_service_node_votes() is called.
     */
    void set_service_node_votes_relayed(const std::vector<service_nodes::quorum_vote_t>& votes);

    /// Re-injects a single checkpoint vote into the p2p flood.  Used as a bridge by the quorumnet
    /// checkpoint-vote handler: a read-only reader relays its checkpoint vote to the checkpoint
    /// quorum over quorumnet (reliable), and a well-connected recipient calls this to flood it into
    /// p2p so the random obligations observers that record checkpoint participation receive it.
    void reflood_checkpoint_vote(const service_nodes::quorum_vote_t& vote);

    bool has_block_weights(uint64_t height, uint64_t nblocks) const;

    /**
     * @brief flushes the bad txs cache
     */
    void flush_bad_txs_cache();

    /**
     * @brief flushes the invalid block cache
     */
    void flush_invalid_blocks();

    /// Time point at which the storage server and lokinet last pinged us
    std::atomic<time_t> m_last_storage_server_ping, m_last_lokinet_ping, m_last_srouter_ping;
    std::atomic<uint16_t> m_storage_https_port{0}, m_storage_omq_port{0};

    uint32_t sn_public_ip() const { return m_sn_public_ip; }
    uint16_t storage_https_port() const { return m_storage_https_port; }
    uint16_t storage_omq_port() const { return m_storage_omq_port; }
    uint16_t quorumnet_port() const { return m_quorumnet_port; }

    /**
     * @brief attempts to relay any transactions in the mempool which need it
     *
     * @return true
     */
    bool relay_txpool_transactions();

    /**
     * @brief returns the oxend config directory
     */
    const fs::path& get_config_directory() const { return m_config_folder; }

  private:
    std::unique_ptr<BlockchainDB> init_blockchain_db(
            fs::path datadir, const boost::program_options::variables_map& vm);

    /**
     * @copydoc Blockchain::add_new_block
     *
     * @note see Blockchain::add_new_block
     */
    bool add_new_block(
            const block& b, block_verification_context& bvc, checkpoint_t const* checkpoint);

    /**
     * @brief validates some simple properties of a transaction
     *
     * Currently checks: tx has inputs,
     *                   tx inputs all of supported type(s),
     *                   tx outputs valid (type, key, amount),
     *                   input and output total amounts don't overflow,
     *                   output amount <= input amount,
     *                   tx not too large,
     *                   each input has a different key image.
     *
     * @param tx the transaction to check
     * @param kept_by_block if the transaction has been in a block
     *
     * @return true if all the checks pass, otherwise false
     */
    bool check_tx_semantic(const transaction& tx, bool kept_by_block) const;
    void check_service_node_ip_address();
    void check_service_node_time();
    void set_semantics_failed(const crypto::hash& tx_hash);

    void parse_incoming_tx_pre(tx_verification_batch_info& tx_info);
    void parse_incoming_tx_accumulated_batch(
            std::vector<tx_verification_batch_info>& tx_info, bool kept_by_block);

    /**
     * @brief act on a set of command line options given
     *
     * @param vm the command line options
     *
     * @return true
     */
    bool handle_command_line(const boost::program_options::variables_map& vm);

    /**
     * @brief verify that each input key image in a transaction is unique
     *
     * @param tx the transaction to check
     *
     * @return false if any key image is repeated, otherwise true
     */
    bool check_tx_inputs_keyimages_diff(const transaction& tx) const;

    /**
     * @brief verify that each ring uses distinct members
     *
     * @param tx the transaction to check
     *
     * @return false if any ring uses duplicate members, true otherwise
     */
    bool check_tx_inputs_ring_members_diff(const transaction& tx) const;

    /**
     * @brief verify that each input key image in a transaction is in
     * the valid domain
     *
     * @param tx the transaction to check
     *
     * @return false if any key image is not in the valid domain, otherwise true
     */
    bool check_tx_inputs_keyimages_domain(const transaction& tx) const;

    /**
     * @brief checks free disk space
     *
     * @return true on success, false otherwise
     */
    bool check_disk_space();

    /**
     * @brief shared per-host chain reader promotion attempt (step 3 of the failover design).
     *
     * Runs only on a read-only reader started with --shared-chain-promote, from the idle loop on
     * m_promote_poll_interval. Tries a non-blocking acquire of the writer lock. While a healthy
     * writer holds it the attempt fails and this daemon stays a reader (no preemption). When it
     * succeeds (the writer exited or self-fenced), this daemon holds leadership and re-execs its
     * own binary in writer mode, carrying the still-held, non-close-on-exec lock fd across the
     * execv so leadership is continuous. On success execv does not return; on failure it exits
     * the process so the freed lock lets another reader promote.
     *
     * @return true (so the periodic task keeps scheduling) while still a reader.
     */
    bool try_promote();
    // Writer-side auto-heal (issue #62 P1): re-verify the writer's own SN-state against consensus
    // (reader marker height if present, else a bounded tip self-audit) and, on a Branch B divergence
    // (writer state good, only a reader's loaded blob was wrong), re-serialise a fresh blob and bump
    // the SN-state epoch so diverged readers reload. Branch A (writer state also bad = poisoned blob)
    // is logged critical only; P1 does not rebuild. No-op if not the shared-chain writer.
    bool writer_sn_state_self_audit();

    /**
     * @brief re-exec this daemon in writer mode, inheriting the held lock fd. Never returns on
     * success; returns only if execv failed.
     *
     * @param lock_fd the held writer-lock descriptor to pass through (kept open across execv)
     */
    void reexec_as_writer(int lock_fd);

    /**
     * @brief a returning DESIGNATED shared-chain writer tries to reclaim the lock from a PROMOTED
     * (failover) writer. Only used on init when a fresh --shared-chain-writer acquire fails because
     * the lock is held. If reclaim is enabled and the current holder's lease says it is a promoted
     * writer, this writes a reclaim request (asking the promoted writer to step down) and retries the
     * acquire until it succeeds or the reclaim timeout elapses. Leaves the lock held on success.
     *
     * @param chain_folder the shared chain directory (where the reclaim marker lives)
     * @param lock_path    the writer lock path (for logging)
     * @return true if the lock was reclaimed and is now held; false otherwise (caller should fail).
     */
    bool reclaim_writer_lock_from_promoted(const fs::path& chain_folder, const fs::path& lock_path);

    /**
     * @brief Initializes service keys by loading or creating.  An Ed25519 key (from which we also
     * get an x25519 key) is always created; the Monero SN keypair is only created when running in
     * Service Node mode (as it is only used to sign registrations and uptime proofs); otherwise
     * the pair will be set to the null keys.
     *
     * @return true on success, false otherwise
     */
    bool init_service_keys();

    /**
     * Checks the given x25519 pubkey against the configured access lists and, if allowed, returns
     * the access level; otherwise returns `denied`.
     */
    oxenmq::AuthLevel omq_check_access(const crypto::x25519_public_key& pubkey) const;

    /**
     * @brief Initializes OxenMQ object, called during init().
     *
     * Does not start it: this gets called to initialize it, then it gets configured with endpoints
     * and listening addresses, then finally a call to `start_oxenmq()` should happen to actually
     * start it.
     */
    void init_oxenmq(const boost::program_options::variables_map& vm);

  public:
    /**
     * @brief Starts OxenMQ listening.
     *
     * Called after all OxenMQ initialization is done.
     */
    void start_oxenmq();

    /**
     * Returns whether to allow the connection and, if so, at what authentication level.
     */
    oxenmq::AuthLevel omq_allow(
            std::string_view ip, std::string_view x25519_pubkey, oxenmq::AuthLevel default_auth);

    /**
     * @brief Internal use only!
     *
     * This returns a mutable reference to the internal auth level map that OxenMQ uses, for
     * internal use only.
     */
    std::unordered_map<crypto::x25519_public_key, oxenmq::AuthLevel>& _omq_auth_level_map() {
        return m_omq_auth;
    }
    oxenmq::TaggedThreadID const& pulse_thread_id() const { return *m_pulse_thread_id; }

    /// Service Node's storage server, lokinet, and Sesion Router versions
    std::array<uint16_t, 3> ss_version;
    std::array<uint16_t, 3> lokinet_version;
    std::array<uint16_t, 3> srouter_version;

    tx_memory_pool mempool;  //!< transaction pool instance
    Blockchain blockchain;   //!< Blockchain instance

    service_nodes::service_node_list service_node_list;

    cryptonote::miner miner;  //!< miner instance

  private:
    /**
     * @brief do the uptime proof logic and calls for idle loop.
     */
    void do_uptime_proof_call();

    /*
     * @brief checks block rate, and warns if it's too slow
     *
     * @return true on success, false otherwise
     */
    bool check_block_rate();

    bool m_test_drop_download = true;  //!< whether or not to drop incoming blocks (for testing)

    uint64_t m_test_drop_download_height =
            0;  //!< height under which to drop incoming blocks, if doing so

    service_nodes::quorum_cop m_quorum_cop;

    std::unique_ptr<eth::L2Tracker> m_l2_tracker;

    std::unique_ptr<eth::bls_aggregator> m_bls_aggregator;

    i_cryptonote_protocol* m_pprotocol;        //!< cryptonote protocol instance
    cryptonote_protocol_stub m_protocol_stub;  //!< cryptonote protocol stub instance

    std::recursive_mutex m_incoming_tx_lock;  //!< incoming transaction lock

    fs::path m_config_folder;  //!< folder to look in for configs and other files

    // m_sn_times keeps track of the services nodes timestamp checks to with other services nodes.
    // If too many of these are out of sync we can assume our service node time is not in sync. lock
    // m_sn_timestamp_mutex when accessing m_sn_times
    std::mutex m_sn_timestamp_mutex;
    service_nodes::participation_history<service_nodes::timesync_entry, 30> m_sn_times;

    /// interval for checking re-relaying txpool transactions
    tools::periodic_task m_txpool_auto_relayer{"pool relay", 2min, false};
    /// interval for checking for disk space
    tools::periodic_task m_check_disk_space_interval{"disk space checker", 10min};
    /// interval for checking our own uptime proof; starts low, but will be set to
    /// get_net_config().UPTIME_PROOF_CHECK_INTERVAL after the first proof goes out.
    tools::periodic_task m_check_uptime_proof_interval{"uptime proof", 30s};
    /// interval for incremental blockchain pruning
    tools::periodic_task m_blockchain_pruning_interval{"pruning interval", 5h};
    /// interval for when we re-relay service node votes
    tools::periodic_task m_service_node_vote_relayer{"vote relay", 2min, false};
    /// interval for when we drop expired uptime proofs
    tools::periodic_task m_sn_proof_cleanup_interval{"proof cleanup", 1h, false};
    /// interval for storing long-term service node state archive.  This is saved on normal exit,
    /// and so this extra timer is intended as a guard against crashing (or an unexpected server
    /// reboot), particularly if oxend was previously running for a very long time.  This is
    /// randomized in 6-7d between calls so that different oxends don't all trigger it at the same
    /// time.
    tools::periodic_task m_sn_archive_state_interval{"sn state storage", 6 * 24h, false, 24h};
    /// interval at which a read-only shared per-host chain reader replays the writer's newly
    /// committed blocks to keep its in-memory service node list current with the tip. Only active
    /// when the chain DB was opened read-only (--db-readonly); a no-op otherwise.
    tools::periodic_task m_sn_reader_refresh_interval{"sn reader refresh", 200ms};
    /// Height up to which a read-only shared-chain reader has driven the quorum cop (checkpoint and
    /// obligation vote generation). Advances with the SN list; 0 means not yet initialised.
    uint64_t m_quorum_cop_readonly_height{0};
    /// interval at which a read-only shared per-host chain reader reloads its in-memory sorted
    /// mempool from the shared txpool, so that if the reader is drawn as the Pulse block producer it
    /// assembles the template from the writer's current pool instead of the snapshot taken at startup.
    /// Only active when the chain DB was opened read-only; a no-op otherwise.
    tools::periodic_task m_txpool_reader_refresh_interval{"txpool reader refresh", 5s};
    /// interval at which a shared per-host chain writer (--shared-chain-writer) persists the recent
    /// service node state, so a read-only reader always loads from a recent blob and only has a
    /// small gap to replay. Distinct from the long-term archive guard above; only active on a
    /// flagged writer.
    tools::periodic_task m_sn_writer_store_interval{"sn writer store", 1min};
    /// interval at which a shared per-host chain writer renews its lease and heartbeats the
    /// self-fence watchdog. Must be shorter than the fence timeout below.
    tools::periodic_task m_writer_lease_interval{"shared-chain lease", 2s};
    /// interval at which a read-only shared per-host chain reader with --shared-chain-promote polls
    /// the writer lock and, on acquiring it, re-execs into writer mode. Only active on a promotable
    /// reader and after the startup grace has elapsed.
    tools::periodic_task m_promote_poll_interval{"shared-chain promote poll", 3s};
    /// interval at which a shared per-host chain writer re-verifies its own SN-state against
    /// consensus (reader marker if present, else a bounded tip self-audit) and, on a Branch B
    /// divergence, re-serialises a fresh blob and bumps the SN-state epoch. Only active on a writer.
    tools::periodic_task m_sn_writer_selfverify_interval{"sn writer self-verify", 30s};
    /// interval at which a read-only shared per-host chain reader polls the SN-state epoch sidecar
    /// and reloads its blob when the writer has bumped it (after a validated heal). Reader-only.
    tools::periodic_task m_sn_epoch_poll_interval{"sn reader epoch poll", 5s};
    /// interval at which a PROMOTED (failover) shared-chain writer checks for a reclaim request from a
    /// returning designated writer and, on finding a live one, steps down. Only active on a promoted
    /// writer.
    tools::periodic_task m_reclaim_check_interval{"shared-chain reclaim check", 1s};
    /// interval for systemd watchdog pings & updating the service Status line
    tools::periodic_task m_systemd_notify_interval{"systemd notifier", 10s};

    /// has the "daemon will sync now" message been shown?
    std::atomic<bool> m_starter_message_showed;

    uint64_t m_target_blockchain_height;  //!< blockchain height target

    network_type m_nettype;  //!< which network are we on?
    uint64_t m_history = 0;  //!< --history: how many recent blocks of bodies/txs to keep (0 = full)
    crypto::secret_key m_fallback_miner_key{};   //!< HF22: signs fallback miner blocks when set
    uint32_t m_fallback_miner_delay_rounds = 0;  //!< HF22: rounds to hold back behind the primary
    uint64_t m_last_fallback_height = 0;         //!< Pulse-recovery: last height a signature fallback was emitted

    fs::path m_checkpoints_path;            //!< path to json checkpoints file
    time_t m_last_json_checkpoints_update;  //!< time when json checkpoints were last updated

    std::atomic_flag
            m_checkpoints_updating;  //!< set if checkpoints are currently updating to avoid
                                     //!< multiple threads attempting to update at once

    bool m_service_node;          // True if running in service node mode
    service_keys m_service_keys;  // Always set, even for non-SN mode -- these can be used for
                                  // public oxenmq rpc

    /// Service Node's public IP and qnet ports
    uint32_t m_sn_public_ip;
    uint16_t m_quorumnet_port;

    /// OxenMQ main object.  Gets created during init().
    std::shared_ptr<oxenmq::OxenMQ> m_omq;

    // Internal opaque data object managed by cryptonote_protocol/quorumnet.cpp.  void pointer to
    // avoid linking issues (protocol does not link against core).
    void* m_quorumnet_state = nullptr;

    // Internal mostly opaque interface to pulse state.
    pulse::pulse m_pulse;

    /// Stores x25519 -> access level for OMQ authentication.
    /// Not to be modified after the OMQ listener starts.
    std::unordered_map<crypto::x25519_public_key, oxenmq::AuthLevel> m_omq_auth;

    size_t block_sync_size;

    time_t start_time;

    std::unordered_set<crypto::hash> bad_semantics_txes[2];
    std::mutex bad_semantics_txes_lock;

    bool m_offline;
    bool m_pad_transactions;
    bool m_has_ip_check_disabled;
    bool m_shared_chain_writer{false};  // --shared-chain-writer: this daemon is the shared-chain writer
    // --shared-chain-dir: directory holding the shared per-host chain (blocks, ons.db, sqlite.db and
    // the writer lock). Empty means the chain lives in m_config_folder (--data-dir) as before; when set
    // the chain lives here while --data-dir keeps this node's service node keys and p2p state.
    fs::path m_shared_chain_folder;
    // Shared per-host chain writer leadership (held only when m_shared_chain_writer and the lock was
    // acquired). The watchdog exits the process if the writer stalls, so the lock frees for a reader.
    std::unique_ptr<shared_chain::writer_lock> m_writer_lock;
    std::unique_ptr<shared_chain::fence_watchdog> m_fence_watchdog;
    // Shared per-host chain reader promotion (--shared-chain-promote): a read-only reader that polls
    // the writer lock and re-execs into writer mode when it can take it. m_promote_lock holds the
    // lock from the winning acquire through the execv (its fd is deliberately not close-on-exec).
    bool m_shared_chain_promote{false};
    // Writer-side auto-heal (issue #62 P1). The SN-state epoch sidecar (file "sn_state.epoch" in the
    // chain dir) is a monotonic counter the writer bumps after a validated heal; a reader reloads its
    // blob when it sees a strictly-higher epoch than the one it loaded. m_loaded = epoch our current
    // in-memory state corresponds to; m_sn_state_epoch = the writer's counter.
    uint64_t m_loaded_sn_state_epoch{0};
    uint64_t m_sn_state_epoch{0};
    // Steady-clock time of this reader's last diverged-marker drop; zero = never. The reader re-arms
    // on marker absence (the writer deletes the marker on every path, including the Branch A and
    // rate-limited paths that do not bump the epoch), throttled by this stamp so a poisoned host does
    // not thrash. Replaces the old one-shot m_sn_diverged_marker_written latch, which could leave a
    // reader that re-diverged within the heal window stuck until a daemon restart.
    std::chrono::steady_clock::time_point m_last_diverged_marker_drop{};
    // Steady-clock time of the last Branch B heal (re-serialise + epoch bump); zero = never. Used to
    // rate-limit Branch B so a re-serialised blob that still diverges on reload trips the design
    // section-8 diagnostic instead of re-healing every self-verify tick.
    std::chrono::steady_clock::time_point m_last_branch_b_heal{};
    std::unique_ptr<shared_chain::writer_lock> m_promote_lock;
    // True when this writer took leadership over via reader promotion (failover), i.e. init adopted an
    // inherited lock fd rather than acquiring fresh. A promoted writer steps down when a returning
    // designated writer asks for the lock back (see m_reclaim_check_interval); a designated writer
    // does not. Set during init alongside the writer-lock acquisition.
    bool m_is_promoted_writer{false};
    // --shared-chain-reclaim-timeout: how long a returning DESIGNATED writer waits for a promoted
    // writer to step down so it can reclaim the lock, instead of failing because the lock is held.
    // Zero disables reclaim (the writer fails as before).
    std::chrono::seconds m_shared_chain_reclaim_timeout{0};
    // Resolved path of the host-local writer lock file (folder/"writer.lock"), set during init so
    // both the writer block and the reader promotion monitor use the same one.
    fs::path m_writer_lock_path;
    // When a promotable reader may first attempt the lock. A startup grace lets an eagerly-starting
    // keyless writer win a cold-start race, so service nodes defer to it (lock-preference).
    std::chrono::steady_clock::time_point m_promote_grace_until{};
    // Test-only (--shared-chain-debug-stall-secs): seconds of uptime after which a writer stops
    // heartbeating so the self-fence watchdog exits it; 0 = off. Used by the failover soak.
    uint64_t m_shared_chain_debug_stall_secs{0};
    bool m_shared_chain_debug_stalled{false};

    // Recently seen proof filter for uptime proofs so that we can drop repeated proofs without
    // processing them.
    struct proof_filter_t {

        std::mutex mut;
        // seen/seen_old store BLAKE2b hashes of (proof || signature || ed_sig) of incoming proofs
        // seen in the last 0-30s, and the last 30-60s.  Every 60s we rotate seen into seen_old, so
        // that (by checking both) we always have de-duplication of any proofs received in the last
        // 30s.
        std::unordered_set<crypto::hash> seen, seen_old;
        static constexpr auto ROTATE_INTERVAL = 30s;
        std::chrono::steady_clock::time_point rotate =
                std::chrono::steady_clock::now() + ROTATE_INTERVAL;

        // Inserts a new proof, rotating seen->seen_old if due.  Thread-safe.  Returns true if the
        // proof was not found and inserted, false if it has been recently seen.
        bool insert(const NOTIFY_BTENCODED_UPTIME_PROOF::request& req);

    } proof_filter;

    struct {
        std::shared_mutex mutex;
        bool building = false;
        uint64_t height = 0;
        int64_t emissions = 0, fees = 0, burnt = 0;
    } m_coinbase_cache;

    std::optional<oxenmq::TaggedThreadID> m_pulse_thread_id;
};
}  // namespace cryptonote

POP_WARNINGS
