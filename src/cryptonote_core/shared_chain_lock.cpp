#include "shared_chain_lock.h"

#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <random>

#include <fmt/std.h>

#include "logging/oxen_logger.h"

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace cryptonote::shared_chain {

static auto logcat = oxen::log::Cat("sharedchain");

namespace {
    // Lease record wire format: a single short line. "XWL1" magic, then the instance id (16 hex), the
    // writer pid, the last-renew wall-clock seconds, and the writer role ('P' designated, 'S'
    // promoted). A reader that cannot parse it treats the lease as absent, which also guards against a
    // torn read of a partial write. The role is a trailing field so an older lease (four fields, no
    // role) still parses, with the role reported as unknown.
    constexpr std::string_view LEASE_MAGIC = "XWL1";
    constexpr size_t LEASE_MAX = 128;

    // Reclaim-request wire format: "XRQ1 <pid> <unix_ts>\n" in "<chain-dir>/writer.reclaim".
    constexpr std::string_view RECLAIM_MAGIC = "XRQ1";
    constexpr const char* RECLAIM_FILE = "writer.reclaim";

    int64_t now_unix() {
        return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
    }

    uint64_t make_instance_id() {
        std::random_device rd;
        return (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
               static_cast<uint64_t>(now_unix());
    }
}  // namespace

writer_lock::writer_lock(fs::path lock_file, char role) :
        m_file{std::move(lock_file)}, m_instance_id{make_instance_id()}, m_role{role} {}

writer_lock::~writer_lock() {
    release();
}

#ifndef _WIN32

bool writer_lock::try_acquire() {
    if (m_held)
        return true;

    // Deliberately no O_CLOEXEC: a promotion must be able to carry this fd (and so the lock) across
    // an execv into writer mode without a gap.
    int fd = ::open(m_file.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd == -1) {
        oxen::log::warning(
                logcat, "shared-chain writer lock: cannot open {}: {}", m_file, std::strerror(errno));
        return false;
    }

    struct flock fl {};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;  // whole file
    if (::fcntl(fd, F_SETLK, &fl) == -1) {
        if (errno == EACCES || errno == EAGAIN)
            // Another process holds the writer lock; this process stays a reader.
            oxen::log::debug(logcat, "shared-chain writer lock already held by another process");
        else
            oxen::log::warning(
                    logcat,
                    "shared-chain writer lock: fcntl lock on {} failed: {}",
                    m_file,
                    std::strerror(errno));
        ::close(fd);
        return false;
    }

    m_fd = fd;
    m_held = true;
    write_record();
    oxen::log::info(
            logcat,
            "shared-chain writer lock acquired on {} (instance {:016x})",
            m_file,
            m_instance_id);
    return true;
}

void writer_lock::write_record() {
    if (m_fd == -1)
        return;
    std::array<char, LEASE_MAX> buf{};
    int n = std::snprintf(
            buf.data(),
            buf.size(),
            "%.*s %016" PRIx64 " %" PRId64 " %" PRId64 " %c\n",
            static_cast<int>(LEASE_MAGIC.size()),
            LEASE_MAGIC.data(),
            m_instance_id,
            static_cast<int64_t>(::getpid()),
            now_unix(),
            m_role);
    if (n <= 0)
        return;
    // One pwrite at offset 0 plus a truncate: the record is small enough that a reader's single read
    // sees it whole, and the truncate removes any longer previous record.
    if (::pwrite(m_fd, buf.data(), static_cast<size_t>(n), 0) != n)
        oxen::log::warning(logcat, "shared-chain writer lease: pwrite failed: {}", std::strerror(errno));
    else if (::ftruncate(m_fd, n) == -1)
        oxen::log::warning(
                logcat, "shared-chain writer lease: ftruncate failed: {}", std::strerror(errno));
}

void writer_lock::renew() {
    if (m_held)
        write_record();
}

void writer_lock::release() {
    if (m_fd != -1) {
        ::close(m_fd);  // closing the fd drops the fcntl lock
        m_fd = -1;
    }
    m_held = false;
}

std::optional<lease_info> writer_lock::read(const fs::path& lock_file) {
    int fd = ::open(lock_file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd == -1)
        return std::nullopt;
    std::array<char, LEASE_MAX> buf{};
    ssize_t n = ::pread(fd, buf.data(), buf.size() - 1, 0);
    ::close(fd);
    if (n <= 0)
        return std::nullopt;
    buf[static_cast<size_t>(n)] = '\0';

    char magic[8] = {};
    char role = WRITER_ROLE_UNKNOWN;
    lease_info info{};
    // Expect: "<magic> <instance:hex> <pid> <renew> [<role>]". The role is optional so an older
    // four-field lease still parses (with role reported as unknown).
    int matched = std::sscanf(
            buf.data(),
            "%7s %" SCNx64 " %" SCNd64 " %" SCNd64 " %c",
            magic,
            &info.instance_id,
            &info.pid,
            &info.renew_unix,
            &role);
    if (matched < 4)
        return std::nullopt;
    if (LEASE_MAGIC != magic)
        return std::nullopt;
    info.role = (matched >= 5) ? role : WRITER_ROLE_UNKNOWN;
    return info;
}

std::unique_ptr<writer_lock> writer_lock::adopt(fs::path lock_file, int fd, char role) {
    if (fd < 0) {
        oxen::log::error(logcat, "shared-chain writer lock adopt: invalid fd {}", fd);
        return nullptr;
    }
    // The fd must be a valid, open descriptor inherited across the execv. If it is not, the
    // promotion lost the lock and must not proceed as a writer.
    if (::fcntl(fd, F_GETFD) == -1) {
        oxen::log::error(
                logcat,
                "shared-chain writer lock adopt: fd {} is not open ({}); lock not inherited",
                fd,
                std::strerror(errno));
        return nullptr;
    }
    // The fd must be the lock file itself, not just any open descriptor.
    struct stat fd_st {};
    struct stat path_st {};
    if (::fstat(fd, &fd_st) == -1 || ::stat(lock_file.c_str(), &path_st) == -1 ||
        fd_st.st_dev != path_st.st_dev || fd_st.st_ino != path_st.st_ino) {
        oxen::log::error(
                logcat,
                "shared-chain writer lock adopt: fd {} is not {}; lock not inherited",
                fd,
                lock_file);
        return nullptr;
    }
    // Re-assert the write lock on the inherited fd. We already hold it (fcntl locks survive execve),
    // so this succeeds for us and is a no-op; a failure means we do not actually hold it.
    struct flock fl {};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    if (::fcntl(fd, F_SETLK, &fl) == -1) {
        oxen::log::error(
                logcat,
                "shared-chain writer lock adopt: cannot confirm lock on fd {}: {}",
                fd,
                std::strerror(errno));
        return nullptr;
    }

    std::unique_ptr<writer_lock> lock{new writer_lock{std::move(lock_file), role}};
    lock->m_fd = fd;  // take ownership of the inherited descriptor as-is (do not reopen)
    lock->m_held = true;
    lock->write_record();  // stamp a fresh lease for this new writer process (new instance id)
    oxen::log::info(
            logcat,
            "shared-chain writer lock adopted on {} across promotion (instance {:016x}, fd {})",
            lock->m_file,
            lock->m_instance_id,
            fd);
    return lock;
}

#else  // _WIN32: the shared per-host chain is a Linux-fleet feature; stub so the daemon still builds.

bool writer_lock::try_acquire() {
    oxen::log::warning(logcat, "shared-chain writer lock is not supported on Windows");
    return false;
}
void writer_lock::write_record() {}
void writer_lock::renew() {}
void writer_lock::release() {
    m_fd = -1;
    m_held = false;
}
std::optional<lease_info> writer_lock::read(const fs::path&) {
    return std::nullopt;
}
std::unique_ptr<writer_lock> writer_lock::adopt(fs::path, int, char) {
    return nullptr;
}

#endif

// ---- reclaim request --------------------------------------------------------------------------
// A small marker file, separate from writer.lock (so it never perturbs the fcntl lock). It is
// cross-platform; only the pid-liveness check is POSIX-guarded.

namespace {
    fs::path reclaim_file_path(const fs::path& chain_dir) { return chain_dir / RECLAIM_FILE; }
}  // namespace

void write_reclaim_request(const fs::path& chain_dir, int64_t pid) {
    std::array<char, 64> buf{};
    int n = std::snprintf(
            buf.data(),
            buf.size(),
            "%.*s %" PRId64 " %" PRId64 "\n",
            static_cast<int>(RECLAIM_MAGIC.size()),
            RECLAIM_MAGIC.data(),
            pid,
            now_unix());
    if (n <= 0)
        return;
    // Write a temp file then rename, so a reader never observes a torn record.
    auto final_path = reclaim_file_path(chain_dir);
    auto tmp_path = final_path;
    tmp_path += ".tmp";
    if (FILE* f = ::fopen(tmp_path.string().c_str(), "wb")) {
        bool ok = std::fwrite(buf.data(), 1, static_cast<size_t>(n), f) == static_cast<size_t>(n);
        std::fclose(f);
        std::error_code ec;
        if (ok)
            fs::rename(tmp_path, final_path, ec);
        if (!ok || ec)
            fs::remove(tmp_path, ec);
    } else {
        oxen::log::warning(
                logcat,
                "shared-chain reclaim request: cannot write {}: {}",
                tmp_path,
                std::strerror(errno));
    }
}

std::optional<reclaim_request> read_reclaim_request(const fs::path& chain_dir) {
    FILE* f = ::fopen(reclaim_file_path(chain_dir).string().c_str(), "rb");
    if (!f)
        return std::nullopt;
    std::array<char, 64> buf{};
    size_t n = std::fread(buf.data(), 1, buf.size() - 1, f);
    std::fclose(f);
    if (n == 0)
        return std::nullopt;
    buf[n] = '\0';
    char magic[8] = {};
    reclaim_request req{};
    if (std::sscanf(buf.data(), "%7s %" SCNd64 " %" SCNd64, magic, &req.pid, &req.ts_unix) != 3)
        return std::nullopt;
    if (RECLAIM_MAGIC != magic)
        return std::nullopt;
    return req;
}

void clear_reclaim_request(const fs::path& chain_dir) {
    std::error_code ec;
    fs::remove(reclaim_file_path(chain_dir), ec);
}

bool reclaim_request_live(const reclaim_request& req) {
    if (now_unix() - req.ts_unix > RECLAIM_REQUEST_FRESH_SECS)
        return false;  // stale: the requester stopped refreshing (likely died)
#ifndef _WIN32
    if (req.pid > 0 && ::kill(static_cast<pid_t>(req.pid), 0) == -1 && errno == ESRCH)
        return false;  // requester process is gone
#endif
    return true;
}

// ---- writer-side auto-heal sidecars (P1) ------------------------------------------------------
// Small marker files next to the chain, separate from writer.lock (so they never perturb the fcntl
// lock). Same atomic temp-file+rename write as the reclaim request, so a reader never sees a torn
// record. Cross-platform.

namespace {
    constexpr const char* EPOCH_FILE = "sn_state.epoch";
    constexpr const char* MARKER_FILE = "sn-state-diverged.marker";
    constexpr std::string_view MARKER_MAGIC = "XDV1";

    void atomic_write(const fs::path& final_path, const char* buf, size_t n) {
        auto tmp_path = final_path;
        tmp_path += ".tmp";
        if (FILE* f = ::fopen(tmp_path.string().c_str(), "wb")) {
            bool ok = std::fwrite(buf, 1, n, f) == n;
            std::fclose(f);
            std::error_code ec;
            if (ok)
                fs::rename(tmp_path, final_path, ec);
            if (!ok || ec)
                fs::remove(tmp_path, ec);
        } else {
            oxen::log::warning(
                    logcat, "shared-chain auto-heal: cannot write {}: {}", tmp_path, std::strerror(errno));
        }
    }
}  // namespace

void write_sn_state_epoch(const fs::path& chain_dir, uint64_t epoch) {
    std::array<char, 32> buf{};
    int n = std::snprintf(buf.data(), buf.size(), "%" PRIu64 "\n", epoch);
    if (n <= 0)
        return;
    atomic_write(chain_dir / EPOCH_FILE, buf.data(), static_cast<size_t>(n));
}

std::optional<uint64_t> read_sn_state_epoch(const fs::path& chain_dir) {
    FILE* f = ::fopen((chain_dir / EPOCH_FILE).string().c_str(), "rb");
    if (!f)
        return std::nullopt;
    std::array<char, 32> buf{};
    size_t n = std::fread(buf.data(), 1, buf.size() - 1, f);
    std::fclose(f);
    if (n == 0)
        return std::nullopt;
    buf[n] = '\0';
    uint64_t epoch = 0;
    if (std::sscanf(buf.data(), "%" SCNu64, &epoch) != 1)
        return std::nullopt;
    return epoch;
}

void write_diverged_marker(const fs::path& chain_dir, const diverged_marker& m) {
    std::array<char, 64> buf{};
    int n = std::snprintf(
            buf.data(),
            buf.size(),
            "%.*s %" PRIu64 " %" PRIu64 "\n",
            static_cast<int>(MARKER_MAGIC.size()),
            MARKER_MAGIC.data(),
            m.height,
            m.reader_epoch);
    if (n <= 0)
        return;
    atomic_write(chain_dir / MARKER_FILE, buf.data(), static_cast<size_t>(n));
}

std::optional<diverged_marker> read_diverged_marker(const fs::path& chain_dir) {
    FILE* f = ::fopen((chain_dir / MARKER_FILE).string().c_str(), "rb");
    if (!f)
        return std::nullopt;
    std::array<char, 64> buf{};
    size_t n = std::fread(buf.data(), 1, buf.size() - 1, f);
    std::fclose(f);
    if (n == 0)
        return std::nullopt;
    buf[n] = '\0';
    char magic[8] = {};
    diverged_marker m{};
    if (std::sscanf(buf.data(), "%7s %" SCNu64 " %" SCNu64, magic, &m.height, &m.reader_epoch) != 3)
        return std::nullopt;
    if (MARKER_MAGIC != magic)
        return std::nullopt;
    return m;
}

void clear_diverged_marker(const fs::path& chain_dir) {
    std::error_code ec;
    fs::remove(chain_dir / MARKER_FILE, ec);
}

// ---- fence_watchdog ---------------------------------------------------------------------------

fence_watchdog::fence_watchdog(
        std::chrono::milliseconds fence_timeout,
        std::chrono::milliseconds check_interval,
        std::function<void()> on_fence,
        std::chrono::milliseconds startup_timeout) :
        m_timeout{fence_timeout},
        m_interval{check_interval},
        m_startup_timeout{startup_timeout},
        m_on_fence{std::move(on_fence)} {}

fence_watchdog::~fence_watchdog() {
    stop();
}

int64_t fence_watchdog::now_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

void fence_watchdog::start() {
    if (m_run.exchange(true))
        return;  // already running
    m_last_beat_ms.store(now_ms(), std::memory_order_relaxed);
    m_fenced.store(false, std::memory_order_relaxed);
    m_beaten.store(false, std::memory_order_relaxed);
    m_thread = std::thread([this] { loop(); });
}

void fence_watchdog::heartbeat() {
    m_last_beat_ms.store(now_ms(), std::memory_order_relaxed);
    m_beaten.store(true, std::memory_order_relaxed);
}

void fence_watchdog::stop() {
    if (!m_run.exchange(false))
        return;
    if (m_thread.joinable())
        m_thread.join();
}

void fence_watchdog::loop() {
    const int64_t timeout_ms = m_timeout.count();
    const int64_t startup_ms = m_startup_timeout.count();
    while (m_run.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(m_interval);
        if (!m_run.load(std::memory_order_relaxed))
            break;
        int64_t idle = now_ms() - m_last_beat_ms.load(std::memory_order_relaxed);
        const bool beaten = m_beaten.load(std::memory_order_relaxed);
        // Once armed by the first heartbeat, fence on a progress stall. Before that, the progress
        // fence is suppressed for a legitimately long startup, but a set startup grace still fences
        // a writer that hangs before it ever heartbeats, so an early hang cannot hold the lock
        // (and the LMDB write mutex) forever.
        const int64_t limit_ms = beaten ? timeout_ms : startup_ms;
        const bool stalled = beaten ? (idle > timeout_ms) : (startup_ms > 0 && idle > startup_ms);
        if (stalled) {
            // The writer has stalled: no progress since arming, or no first heartbeat within the
            // startup grace. Fire once.
            if (!m_fenced.exchange(true)) {
                oxen::log::error(
                        logcat,
                        "shared-chain writer self-fence: {} ({} ms, limit {} ms); stopping writes{}",
                        beaten ? "no progress since arming" : "no first heartbeat within startup grace",
                        idle,
                        limit_ms,
                        beaten ? ""
                               : "; the service-node-list rescan did not finish within the startup "
                                 "grace. Raise --shared-chain-startup-fence-secs on this host if its "
                                 "rescan legitimately needs longer (0 disables the startup fence).");
                if (m_on_fence)
                    m_on_fence();
            }
            break;  // after firing, stop checking (on_fence is expected to exit the process)
        }
    }
}

}  // namespace cryptonote::shared_chain
