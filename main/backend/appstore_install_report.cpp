/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_install_report.hpp"

#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <signal.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <openssl/evp.h>

#ifdef APPSTORE_USE_LIBCURL
#include <curl/curl.h>
#endif

extern char **environ;

namespace appstore {
namespace install_report {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char *kInstallReportUrlEnv = "M5APPSTORE_INSTALL_REPORT_URL";
constexpr const char *kInstallReportCaEnv = "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE";
constexpr const char *kInstallReportTimeoutEnv = "M5APPSTORE_INSTALL_REPORT_TIMEOUT";
constexpr const char *kInstallReportSerialFileEnv = "M5APPSTORE_INSTALL_REPORT_SERIAL_FILE";
constexpr const char *kTestSystemctlEnv = "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL";
constexpr const char *kInstallationsPath = "/v1/installations";
constexpr const char *kQueueDirName = "install-reports.d";
constexpr const char *kRejectedDirName = "install-reports.rejected";
constexpr const char *kLegacyQueueFileName = "install-reports.json";
constexpr const char *kQueueLockName = "install-reports.lock";
constexpr const char *kFlushLockName = "install-reports.flush.lock";
constexpr const char *kLegacyStagedDirName = "install-reports.staged";
constexpr const char *kDiagnosticsFileName = "install-reports.diagnostics.log";
constexpr size_t kMaxPayloadBytes = 1024;
constexpr size_t kMaxEntriesPerFlush = 4;
constexpr size_t kMaxRecordFileBytes = 64 * 1024;
constexpr size_t kMaxLegacyQueueBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSerialFileBytes = 4096;
constexpr size_t kMaxCpuinfoBytes = 256 * 1024;
constexpr int kDefaultTimeoutSeconds = 8;
constexpr int kMaximumTimeoutSeconds = 30;
constexpr int kDefaultBackoffMaxSeconds = 12 * 60 * 60;
constexpr long long kDefaultFlushBudgetMs = 6000;
constexpr long long kTickWritebackRetryMs = 2000;
constexpr long long kWritebackLockRetryMs = 25;
constexpr long long kFirstEnqueueLockWaitMs = 200;
constexpr long long kFirstEnqueueLockRetryMs = 5;
constexpr long long kWorkerMinCycleMs = 250;
constexpr long long kWorkerMaxSleepMs = 3600000;
constexpr long long kDiagnosticThrottleMs = 60000;
constexpr long long kSystemctlWaitMs = 200;
#ifdef APPSTORE_USE_LIBCURL
constexpr long kCancelPollMs = 20;
#endif

struct ReportConfig {
    bool enabled = false;
    std::string endpoint;
    std::string ca_bundle;
    int timeout_seconds = kDefaultTimeoutSeconds;
};

struct QueueEntry {
    std::string id;
    std::string uuid;
    std::string device_hash;
    std::string package;
    std::string endpoint;
    int attempts = 0;
    long long next_attempt_at = 0;
    int hash_version = 0;
};

struct FileIdentity {
    bool valid = false;
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    long long mtime_sec = 0;
    long long mtime_nsec = 0;

    bool matches(const struct stat &info) const
    {
        if (!valid) return true;
        return info.st_dev == dev && info.st_ino == ino &&
               info.st_size == size &&
               static_cast<long long>(info.st_mtim.tv_sec) == mtime_sec &&
               static_cast<long long>(info.st_mtim.tv_nsec) == mtime_nsec;
    }
};

FileIdentity identity_from_stat(const struct stat &info)
{
    FileIdentity identity;
    identity.valid = true;
    identity.dev = info.st_dev;
    identity.ino = info.st_ino;
    identity.size = info.st_size;
    identity.mtime_sec = static_cast<long long>(info.st_mtim.tv_sec);
    identity.mtime_nsec = static_cast<long long>(info.st_mtim.tv_nsec);
    return identity;
}

struct PendingOutcome {
    std::string id;
    std::string uuid;
    std::string endpoint;
    std::string device_hash;
    std::string package;
    DeliveryOutcome outcome = DeliveryOutcome::Retry;
    int base_attempts = 0;
    int attempts_after = 0;
    long long next_attempt_at = 0;
    int hash_version = 0;
    std::string reject_reason;
    FileIdentity source;
};

struct EventFile {
    QueueEntry entry;
    fs::path path;
    std::string filename;
    FileIdentity identity;
};

struct ScanResult {
    bool dir_exists = false;
    bool io_error = false;
    bool preserve_timer = false;
    bool had_issues = false;
    std::vector<EventFile> events;
    std::vector<std::string> suppressed_ids;
};

std::mutex g_diagnostic_mutex;
std::map<std::string, long long> g_diagnostic_last_ms;

long long monotonic_milliseconds()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string diagnostic_scope(const fs::path &state_dir)
{
    return state_dir.empty() ? std::string() : state_dir.lexically_normal().string();
}

void append_diagnostic_file(const fs::path &state_dir, const std::string &line)
{
    if (state_dir.empty()) return;
    std::error_code ec;
    if (!fs::is_directory(state_dir, ec) || ec) return;
    const fs::path path = state_dir / kDiagnosticsFileName;
    const int fd =
        ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t offset = 0;
    while (offset < line.size()) {
        const ssize_t written = ::write(fd, line.data() + offset, line.size() - offset);
        if (written < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (written == 0) break;
        offset += static_cast<size_t>(written);
    }
    ::close(fd);
}

// Emits a redacted local diagnostic.  Callers must never include raw serial
// values, complete device hashes or response bodies in `message`.
void emit_diagnostic(const fs::path &state_dir, const std::string &kind,
                     const std::string &message)
{
    try {
        const std::string key = diagnostic_scope(state_dir) + "\n" + kind;
        const long long now_ms = monotonic_milliseconds();
        {
            std::lock_guard<std::mutex> lock(g_diagnostic_mutex);
            const auto found = g_diagnostic_last_ms.find(key);
            if (found != g_diagnostic_last_ms.end() &&
                now_ms - found->second < kDiagnosticThrottleMs)
                return;
            g_diagnostic_last_ms[key] = now_ms;
        }
        const std::string line =
            "WARNING\tinstall-report\t" + message + "\n";
        std::fwrite(line.data(), 1, line.size(), stderr);
        std::fflush(stderr);
        append_diagnostic_file(state_dir, line);
    } catch (...) {
    }
}

int parse_bounded_env(const char *name, int fallback, int minimum, int maximum)
{
    const char *value = std::getenv(name);
    if (!value || !value[0]) return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (!end || *end != '\0' || parsed < minimum || parsed > maximum) return fallback;
    return static_cast<int>(parsed);
}

ReportConfig load_report_config(const fs::path &state_dir)
{
    ReportConfig config;
    std::string endpoint;
    const char *raw_url = std::getenv(kInstallReportUrlEnv);
    if (!resolve_configured_endpoint(endpoint)) {
        if (raw_url && raw_url[0]) {
            emit_diagnostic(state_dir, "invalid-url",
                            "invalid M5APPSTORE_INSTALL_REPORT_URL override; reporting disabled");
        }
        return config;
    }
    config.endpoint = endpoint;
    config.enabled = true;
    const char *serial_file = std::getenv(kInstallReportSerialFileEnv);
    if (serial_file && serial_file[0] && is_production_endpoint(config.endpoint)) {
        // Test serial injection must never be able to feed the production
        // endpoint.
        emit_diagnostic(state_dir, "serial-file-official",
                        "test serial override refused for the production report endpoint; "
                        "reporting disabled");
        config.enabled = false;
        config.endpoint.clear();
        return config;
    }
    if (const char *ca = std::getenv(kInstallReportCaEnv); ca && ca[0])
        config.ca_bundle = ca;
    config.timeout_seconds =
        parse_bounded_env(kInstallReportTimeoutEnv, kDefaultTimeoutSeconds, 1,
                          kMaximumTimeoutSeconds);
    return config;
}

std::string expand_home_path(std::string value)
{
    if (value.rfind("~/", 0) == 0) {
        const char *home = std::getenv("HOME");
        value = std::string(home && home[0] ? home : ".") + value.substr(1);
    }
    return value;
}

fs::path default_state_dir()
{
    return fs::path(expand_home_path("~/.local/share/cardputerzero-appstore"));
}

fs::path queue_dir(const fs::path &state_dir)
{
    return state_dir / kQueueDirName;
}

fs::path rejected_dir(const fs::path &state_dir)
{
    return state_dir / kRejectedDirName;
}

bool test_systemctl_seam_active(const fs::path &state_dir, const ReportConfig &config)
{
    const char *fake = std::getenv(kTestSystemctlEnv);
    if (!fake || !fake[0]) return false;
    // The test seam is deliberately restricted to isolated non-production
    // endpoints and non-default state directories so it can never redirect or
    // inject test traffic into the production endpoint.
    if (!config.enabled || is_production_endpoint(config.endpoint)) return false;
    if (state_dir.empty()) return false;
    if (state_dir.lexically_normal() == default_state_dir().lexically_normal())
        return false;
    return fake[0] == '/';
}

bool timer_coordination_enabled(const fs::path &state_dir, const ReportConfig &config)
{
    if (!config.enabled) return false;
    if (test_systemctl_seam_active(state_dir, config)) return true;
    const char *raw_url = std::getenv(kInstallReportUrlEnv);
    if (raw_url != nullptr) return false;
    if (!is_production_endpoint(config.endpoint)) return false;
    if (state_dir.empty()) return false;
    return state_dir.lexically_normal() ==
           default_state_dir().lexically_normal();
}

bool read_limited_file(const fs::path &path, std::string &out, size_t limit)
{
    out.clear();
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    char buffer[4096];
    while (input && out.size() < limit) {
        input.read(buffer, static_cast<std::streamsize>(std::min(sizeof(buffer), limit - out.size())));
        const std::streamsize count = input.gcount();
        if (count <= 0) break;
        out.append(buffer, static_cast<size_t>(count));
    }
    return true;
}

bool valid_hash(const std::string &hash)
{
    if (hash.size() != 64) return false;
    return std::all_of(hash.begin(), hash.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

enum class LockAttemptStatus {
    Acquired,
    Busy,
    Error,
};

struct LockAttempt {
    LockAttemptStatus status = LockAttemptStatus::Error;
    int fd = -1;
};

LockAttempt try_acquire_report_lock(const fs::path &path)
{
    LockAttempt result;
    const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return result;
    for (;;) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            result.status = LockAttemptStatus::Acquired;
            result.fd = fd;
            return result;
        }
        if (errno == EINTR) continue;
        const bool busy = errno == EWOULDBLOCK || errno == EAGAIN;
        ::close(fd);
        result.status = busy ? LockAttemptStatus::Busy : LockAttemptStatus::Error;
        return result;
    }
}

void release_report_lock(int fd)
{
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    ::close(fd);
}

bool valid_event_id(const std::string &id)
{
    if (id.empty() || id.size() > 128) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '-' || ch == '_';
    });
}

std::string event_file_name(const std::string &id)
{
    return id + ".json";
}

bool normalize_app_uuid_impl(const std::string &raw, std::string &normalized)
{
    normalized.clear();
    if (raw.size() != 36) return false;
    std::string value;
    value.reserve(36);
    bool all_zero = true;
    bool all_same = true;
    char first = '\0';
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (raw[i] != '-') return false;
            value.push_back('-');
            continue;
        }
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        char lower = static_cast<char>(ch);
        if (ch >= 'A' && ch <= 'F') lower = static_cast<char>(ch - 'A' + 'a');
        if (!((lower >= '0' && lower <= '9') || (lower >= 'a' && lower <= 'f')))
            return false;
        if (lower != '0') all_zero = false;
        if (first == '\0') first = lower;
        if (lower != first) all_same = false;
        value.push_back(lower);
    }
    if (all_zero || all_same) return false;
    normalized = std::move(value);
    return true;
}

std::string make_event_id()
{
    static std::atomic<unsigned long long> counter{0};
    const auto now = std::chrono::system_clock::now().time_since_epoch().count();
    std::ostringstream value;
    value << std::hex << now << '-' << static_cast<long>(::getpid()) << '-'
          << counter.fetch_add(1, std::memory_order_relaxed);
    return value.str();
}

bool parse_queue_item(const json &item, QueueEntry &entry)
{
    if (!item.is_object()) return false;
    if (!item.contains("id") || !item["id"].is_string()) return false;
    if (!item.contains("device_hash") || !item["device_hash"].is_string()) return false;
    if (!item.contains("package") || !item["package"].is_string()) return false;
    const std::string id = item["id"].get<std::string>();
    if (id.empty()) return false;
    entry = QueueEntry();
    entry.id = id;
    std::string parsed_uuid;
    if (item.contains("uuid")) {
        if (!item["uuid"].is_string()) return false;
        if (!normalize_app_uuid_impl(item["uuid"].get<std::string>(), parsed_uuid))
            return false;
        if (parsed_uuid != id) return false;
    } else {
        // A UUID-shaped id without the `uuid` field is an inconsistent
        // new-format record; legacy random ids never have UUID shape.
        std::string uuid_shaped;
        if (normalize_app_uuid_impl(id, uuid_shaped)) return false;
    }
    entry.uuid = std::move(parsed_uuid);
    entry.device_hash = item["device_hash"].get<std::string>();
    entry.package = item["package"].get<std::string>();
    if (item.contains("endpoint")) {
        if (!item["endpoint"].is_string()) return false;
        entry.endpoint = item["endpoint"].get<std::string>();
    }
    if (item.contains("attempts")) {
        if (!item["attempts"].is_number_integer()) return false;
        const long long attempts = item["attempts"].get<long long>();
        entry.attempts = attempts < 0 ? 0 : static_cast<int>(std::min<long long>(attempts, 1000000));
    }
    if (item.contains("next_attempt_at")) {
        if (!item["next_attempt_at"].is_number_integer()) return false;
        const long long next = item["next_attempt_at"].get<long long>();
        entry.next_attempt_at = next < 0 ? 0 : next;
    }
    if (item.contains("hash_version")) {
        if (!item["hash_version"].is_number_integer()) return false;
        const long long version = item["hash_version"].get<long long>();
        entry.hash_version =
            version < 0 ? 0 : static_cast<int>(std::min<long long>(version, 1000000));
    }
    return true;
}

json queue_json(const std::vector<QueueEntry> &entries)
{
    json list = json::array();
    for (const auto &entry : entries) {
        json item = {{"id", entry.id},
                     {"device_hash", entry.device_hash},
                     {"package", entry.package},
                     {"endpoint", entry.endpoint},
                     {"attempts", entry.attempts},
                     {"next_attempt_at", entry.next_attempt_at}};
        if (!entry.uuid.empty()) item["uuid"] = entry.uuid;
        if (entry.hash_version > 0) item["hash_version"] = entry.hash_version;
        list.push_back(std::move(item));
    }
    return {{"schema_version", 1}, {"entries", std::move(list)}};
}

std::string entry_file_text(const QueueEntry &entry)
{
    return queue_json(std::vector<QueueEntry>{entry}).dump(2) + "\n";
}

void fsync_directory(const fs::path &directory)
{
    const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

bool ensure_private_dir(const fs::path &directory)
{
    std::error_code ec;
    const fs::file_status existing = fs::symlink_status(directory, ec);
    if (!ec) return fs::is_directory(existing);
    if (ec != std::errc::no_such_file_or_directory &&
        ec != std::errc::not_a_directory)
        return false;
    ec.clear();
    fs::create_directories(directory, ec);
    if (ec) {
        ec.clear();
        return fs::is_directory(directory, ec) && !ec;
    }
    ::chmod(directory.c_str(), 0700);
    return true;
}

fs::path write_temp_file(const fs::path &directory, const std::string &name_prefix,
                         const std::string &text)
{
    static std::atomic<unsigned long long> temporary_counter{0};
    fs::path temporary;
    int fd = -1;
    for (int attempt = 0; attempt < 32 && fd < 0; ++attempt) {
        std::ostringstream name;
        name << '.' << name_prefix << ".tmp." << static_cast<long>(::getpid()) << '.'
             << temporary_counter.fetch_add(1, std::memory_order_relaxed);
        temporary = directory / name.str();
        fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) throw std::runtime_error("unable to create install report temporary file");
    try {
        size_t offset = 0;
        while (offset < text.size()) {
            const ssize_t written = ::write(fd, text.data() + offset, text.size() - offset);
            if (written < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("unable to write install report record");
            }
            if (written == 0)
                throw std::runtime_error("unable to write install report record");
            offset += static_cast<size_t>(written);
        }
        if (::fsync(fd) != 0)
            throw std::runtime_error("unable to sync install report record");
        if (::close(fd) != 0) {
            fd = -1;
            throw std::runtime_error("unable to close install report record");
        }
        fd = -1;
        return temporary;
    } catch (...) {
        if (fd >= 0) ::close(fd);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

void write_event_exclusive(const fs::path &target, const QueueEntry &entry)
{
    if (!ensure_private_dir(target.parent_path()))
        throw std::runtime_error("unable to create report queue directory");
    const fs::path temporary =
        write_temp_file(target.parent_path(), target.filename().string(), entry_file_text(entry));
    try {
        if (::link(temporary.c_str(), target.c_str()) != 0) {
            const int error = errno;
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw std::runtime_error(error == EEXIST
                                         ? "install report record already exists"
                                         : "unable to publish install report record");
        }
        std::error_code ignored;
        fs::remove(temporary, ignored);
        fsync_directory(target.parent_path());
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

void write_event_replace(const fs::path &target, const QueueEntry &entry)
{
    if (!ensure_private_dir(target.parent_path()))
        throw std::runtime_error("unable to create report queue directory");
    const fs::path temporary =
        write_temp_file(target.parent_path(), target.filename().string(), entry_file_text(entry));
    try {
        if (::rename(temporary.c_str(), target.c_str()) != 0) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
            throw std::runtime_error("unable to update install report record");
        }
        fsync_directory(target.parent_path());
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

enum class ReadEventStatus {
    Ok,
    Missing,
    Corrupt,
    Ignored,
    IoError,
};

bool parse_event_text(const std::string &text, const std::string &expected_id,
                      QueueEntry &entry)
{
    try {
        const json root = json::parse(text);
        if (!root.is_object()) return false;
        QueueEntry parsed;
        if (root.contains("entries")) {
            if (!root["entries"].is_array() || root["entries"].size() != 1) return false;
            if (!parse_queue_item(root["entries"][0], parsed)) return false;
        } else {
            if (!parse_queue_item(root, parsed)) return false;
        }
        if (!valid_event_id(parsed.id)) return false;
        if (!expected_id.empty() && parsed.id != expected_id) return false;
        entry = std::move(parsed);
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_legacy_queue_text(const std::string &text, std::vector<QueueEntry> &entries)
{
    entries.clear();
    try {
        const json root = json::parse(text);
        if (!root.is_object() || !root.contains("entries") || !root["entries"].is_array())
            return false;
        for (const auto &item : root["entries"]) {
            QueueEntry entry;
            if (!parse_queue_item(item, entry)) {
                entries.clear();
                return false;
            }
            entries.push_back(std::move(entry));
        }
        return true;
    } catch (...) {
        entries.clear();
        return false;
    }
}

ReadEventStatus read_event_file(const fs::path &path, const std::string &filename,
                                const std::string &expected_id, QueueEntry &entry,
                                FileIdentity &identity)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) return ReadEventStatus::Missing;
        if (errno == ELOOP) return ReadEventStatus::Ignored;
        if (errno == EISDIR) return ReadEventStatus::Ignored;
        return ReadEventStatus::IoError;
    }
    struct stat info {};
    if (fstat(fd, &info) != 0) {
        ::close(fd);
        return ReadEventStatus::IoError;
    }
    if (!S_ISREG(info.st_mode)) {
        ::close(fd);
        return ReadEventStatus::Ignored;
    }
    if (static_cast<unsigned long long>(info.st_size) > kMaxRecordFileBytes) {
        ::close(fd);
        return ReadEventStatus::Corrupt;
    }
    std::string text;
    char buffer[4096];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return ReadEventStatus::IoError;
        }
        if (count == 0) break;
        text.append(buffer, static_cast<size_t>(count));
        if (text.size() > kMaxRecordFileBytes) {
            ::close(fd);
            return ReadEventStatus::Corrupt;
        }
    }
    struct stat after {};
    const bool have_after = fstat(fd, &after) == 0;
    ::close(fd);
    if (have_after && (after.st_ino != info.st_ino || after.st_dev != info.st_dev))
        return ReadEventStatus::IoError;
    if (have_after) info = after;
    std::string expected = expected_id;
    if (expected.empty()) {
        constexpr size_t kSuffixLength = 5;
        if (filename.size() > kSuffixLength &&
            filename.compare(filename.size() - kSuffixLength, kSuffixLength, ".json") == 0)
            expected = filename.substr(0, filename.size() - kSuffixLength);
    }
    if (!parse_event_text(text, expected, entry))
        return ReadEventStatus::Corrupt;
    identity = identity_from_stat(info);
    return ReadEventStatus::Ok;
}

bool valid_json_record_name(const std::string &filename, std::string &id)
{
    constexpr size_t kSuffixLength = 5;
    if (filename.size() <= kSuffixLength ||
        filename.compare(filename.size() - kSuffixLength, kSuffixLength, ".json") != 0)
        return false;
    const std::string candidate = filename.substr(0, filename.size() - kSuffixLength);
    if (!valid_event_id(candidate)) return false;
    id = candidate;
    return true;
}

std::string event_key(const QueueEntry &entry)
{
    return entry.endpoint + "\n" + std::to_string(entry.hash_version) + "\n" +
           entry.device_hash + "\n" + entry.package + "\n" + entry.uuid;
}

enum class DirOpenStatus {
    Ok,
    Missing,
    Refused,
    Error,
};

DirOpenStatus open_directory_nofollow(const fs::path &path, DIR *&dir)
{
    dir = nullptr;
    const int fd =
        ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return DirOpenStatus::Missing;
        if (errno == ELOOP || errno == ENOTDIR) return DirOpenStatus::Refused;
        return DirOpenStatus::Error;
    }
    dir = ::fdopendir(fd);
    if (!dir) {
        ::close(fd);
        return DirOpenStatus::Error;
    }
    return DirOpenStatus::Ok;
}

bool move_to_rejected_locked(const fs::path &state_dir, const fs::path &source,
                             const std::string &filename, const std::string &reason)
{
    const fs::path target_dir = rejected_dir(state_dir);
    if (!ensure_private_dir(target_dir)) {
        emit_diagnostic(state_dir, "quarantine-failed",
                        "report quarantine directory unavailable; record preserved");
        return false;
    }
    std::string stem = filename;
    const std::string suffix = ".json";
    if (stem.size() > suffix.size() &&
        stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0)
        stem = stem.substr(0, stem.size() - suffix.size());
    fs::path destination = target_dir / (stem + ".json");
    for (int counter = 1; counter < 10000; ++counter) {
        struct stat existing {};
        if (::lstat(destination.c_str(), &existing) != 0 && errno == ENOENT) break;
        destination = target_dir / (stem + "-" + std::to_string(counter) + ".json");
    }
    if (::rename(source.c_str(), destination.c_str()) != 0) {
        if (errno == ENOENT) {
            emit_diagnostic(state_dir, "quarantine-gone",
                            "report record disappeared before quarantine");
            return true;
        }
        emit_diagnostic(state_dir, "quarantine-failed",
                        "unable to move report record to quarantine");
        return false;
    }
    fsync_directory(target_dir);
    fsync_directory(source.parent_path());
    emit_diagnostic(state_dir, "quarantined:" + reason,
                    "report record moved to rejected quarantine: " + reason);
    return true;
}

enum class FileReverifyStatus {
    Ok,
    Missing,
    Changed,
};

FileReverifyStatus reverify_event_file(const EventFile &event)
{
    struct stat info {};
    if (::lstat(event.path.c_str(), &info) != 0) {
        if (errno == ENOENT) return FileReverifyStatus::Missing;
        return FileReverifyStatus::Changed;
    }
    if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode) ||
        !event.identity.matches(info)) {
        return FileReverifyStatus::Changed;
    }
    QueueEntry current;
    FileIdentity current_identity;
    const ReadEventStatus status =
        read_event_file(event.path, event.filename, event.entry.id, current,
                        current_identity);
    if (status == ReadEventStatus::Missing) return FileReverifyStatus::Missing;
    if (status != ReadEventStatus::Ok) return FileReverifyStatus::Changed;
    if (current.id != event.entry.id || current.uuid != event.entry.uuid ||
        current.endpoint != event.entry.endpoint ||
        current.device_hash != event.entry.device_hash ||
        current.package != event.entry.package ||
        current.attempts != event.entry.attempts ||
        current.next_attempt_at != event.entry.next_attempt_at ||
        current.hash_version != event.entry.hash_version) {
        return FileReverifyStatus::Changed;
    }
    return FileReverifyStatus::Ok;
}

// Idempotently merges independent files that describe the same pending event
// (same endpoint/hash_version/device_hash/package).  The retained primary
// record keeps its original id and any valid retry schedule (attempts/
// next_attempt_at); duplicate files are removed only after re-verifying every
// involved file's identity and content under the queue mutation lock.
bool merge_duplicate_events_locked(const fs::path &state_dir, ScanResult &result)
{
    if (result.events.size() < 2) return true;
    std::map<std::string, std::vector<size_t>> groups;
    for (size_t index = 0; index < result.events.size(); ++index)
        groups[event_key(result.events[index].entry)].push_back(index);
    std::vector<bool> keep(result.events.size(), true);
    bool merged_any = false;
    for (const auto &group : groups) {
        const std::vector<size_t> &indexes = group.second;
        if (indexes.size() < 2) continue;
        size_t main_index = indexes[0];
        for (size_t pos = 1; pos < indexes.size(); ++pos) {
            const size_t candidate_index = indexes[pos];
            const QueueEntry &candidate = result.events[candidate_index].entry;
            const QueueEntry &best = result.events[main_index].entry;
            const bool candidate_scheduled =
                candidate.attempts > 0 || candidate.next_attempt_at > 0;
            const bool best_scheduled =
                best.attempts > 0 || best.next_attempt_at > 0;
            bool candidate_better = false;
            if (candidate_scheduled != best_scheduled)
                candidate_better = candidate_scheduled;
            else if (candidate.attempts != best.attempts)
                candidate_better = candidate.attempts > best.attempts;
            else if (candidate.next_attempt_at != best.next_attempt_at)
                candidate_better = candidate.next_attempt_at > best.next_attempt_at;
            else
                candidate_better =
                    result.events[candidate_index].filename <
                    result.events[main_index].filename;
            if (candidate_better) main_index = candidate_index;
        }
        std::vector<size_t> available_duplicates;
        bool reliable = true;
        const FileReverifyStatus main_status =
            reverify_event_file(result.events[main_index]);
        if (main_status != FileReverifyStatus::Ok) {
            reliable = false;
        } else {
            for (const size_t index : indexes) {
                if (index == main_index) continue;
                const FileReverifyStatus duplicate_status =
                    reverify_event_file(result.events[index]);
                if (duplicate_status == FileReverifyStatus::Ok)
                    available_duplicates.push_back(index);
                else if (duplicate_status == FileReverifyStatus::Changed)
                    reliable = false;
                // Missing duplicates are already gone; drop them below.
            }
        }
        if (!reliable) {
            emit_diagnostic(state_dir, "merge-recheck",
                            "report record changed during duplicate merge; retrying");
            result.io_error = true;
            result.had_issues = true;
            return false;
        }
        for (const size_t index : indexes) {
            if (index == main_index) continue;
            keep[index] = false;
            result.suppressed_ids.push_back(result.events[index].entry.id);
        }
        for (const size_t index : available_duplicates) {
            const fs::path &path = result.events[index].path;
            if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
                emit_diagnostic(state_dir, "merge-unlink-failed",
                                "duplicate report record preserved; cleanup retry pending");
                result.preserve_timer = true;
            }
        }
        merged_any = true;
    }
    if (!merged_any) return true;
    std::vector<EventFile> merged;
    merged.reserve(result.events.size());
    for (size_t index = 0; index < result.events.size(); ++index) {
        if (keep[index]) merged.push_back(std::move(result.events[index]));
    }
    result.events = std::move(merged);
    fsync_directory(queue_dir(state_dir));
    return true;
}

bool scan_queue_dir_locked(const fs::path &state_dir, bool quarantine_corrupt,
                           ScanResult &result, bool merge_duplicates = false)
{
    result = ScanResult();
    const fs::path dir_path = queue_dir(state_dir);
    DIR *dir = nullptr;
    const DirOpenStatus open_status = open_directory_nofollow(dir_path, dir);
    if (open_status == DirOpenStatus::Missing) return true;
    if (open_status == DirOpenStatus::Refused) {
        emit_diagnostic(state_dir, "queue-dir-refused",
                        "report queue directory is a symlink or non-directory; refused");
        result.io_error = true;
        result.had_issues = true;
        return false;
    }
    if (open_status == DirOpenStatus::Error || !dir) {
        emit_diagnostic(state_dir, "queue-unreadable",
                        "report queue directory unreadable; preserved");
        result.io_error = true;
        result.had_issues = true;
        return false;
    }
    result.dir_exists = true;
    std::vector<std::string> names;
    errno = 0;
    while (struct dirent *item = ::readdir(dir)) {
        const std::string name = item->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    const int read_error = errno;
    ::closedir(dir);
    if (read_error != 0) {
        emit_diagnostic(state_dir, "queue-unreadable",
                        "report queue directory unreadable; preserved");
        result.io_error = true;
        return false;
    }
    std::sort(names.begin(), names.end());
    for (const auto &name : names) {
        if (name.empty() || name[0] == '.') continue;
        std::string id;
        if (!valid_json_record_name(name, id)) continue;
        const fs::path path = dir_path / name;
        struct stat info {};
        if (::lstat(path.c_str(), &info) != 0) {
            if (errno == ENOENT) continue;
            emit_diagnostic(state_dir, "queue-unreadable",
                            "report record stat failed; preserved");
            result.preserve_timer = true;
            result.had_issues = true;
            continue;
        }
        if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) {
            result.had_issues = true;
            emit_diagnostic(state_dir, "nonregular-record",
                            "symlink or non-regular report record rejected");
            continue;
        }
        QueueEntry entry;
        FileIdentity identity;
        const ReadEventStatus status = read_event_file(path, name, id, entry, identity);
        if (status == ReadEventStatus::Ok) {
            result.events.push_back(EventFile{std::move(entry), path, name, identity});
        } else if (status == ReadEventStatus::Missing) {
            continue;
        } else if (status == ReadEventStatus::Corrupt) {
            result.had_issues = true;
            if (quarantine_corrupt) {
                if (!move_to_rejected_locked(state_dir, path, name, "corrupt record"))
                    result.preserve_timer = true;
            } else {
                emit_diagnostic(state_dir, "corrupt-record",
                                "corrupt report record preserved");
                result.preserve_timer = true;
            }
        } else if (status == ReadEventStatus::Ignored) {
            result.had_issues = true;
        } else {
            result.preserve_timer = true;
            result.had_issues = true;
            emit_diagnostic(state_dir, "queue-unreadable",
                            "report record unreadable or corrupt; preserved");
        }
    }
    if (merge_duplicates && !merge_duplicate_events_locked(state_dir, result)) {
        return false;
    }
    return !result.io_error;
}

bool migrate_legacy_locked(const fs::path &state_dir, const ScanResult &existing)
{
    std::set<std::string> existing_keys;
    std::set<std::string> existing_ids;
    for (const auto &event : existing.events) {
        existing_keys.insert(event_key(event.entry));
        existing_ids.insert(event.entry.id);
    }
    const fs::path legacy_main = state_dir / kLegacyQueueFileName;
    struct stat main_info {};
    const bool main_lstat_ok = ::lstat(legacy_main.c_str(), &main_info) == 0;
    if (main_lstat_ok || errno != ENOENT) {
        if (!main_lstat_ok) {
            emit_diagnostic(state_dir, "legacy-unreadable",
                            "legacy report queue stat failed; preserved");
            return false;
        }
        if (S_ISLNK(main_info.st_mode) || !S_ISREG(main_info.st_mode)) {
            emit_diagnostic(state_dir, "legacy-nonregular",
                            "legacy report queue is not a regular file; preserved");
            return false;
        }
        const int fd = ::open(legacy_main.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            emit_diagnostic(state_dir, "legacy-unreadable",
                            "legacy report queue unreadable; preserved");
            return false;
        }
        std::string text;
        char buffer[4096];
        bool read_ok = true;
        for (;;) {
            const ssize_t count = ::read(fd, buffer, sizeof(buffer));
            if (count < 0) {
                if (errno == EINTR) continue;
                read_ok = false;
                break;
            }
            if (count == 0) break;
            text.append(buffer, static_cast<size_t>(count));
            if (text.size() > kMaxLegacyQueueBytes) {
                read_ok = false;
                break;
            }
        }
        ::close(fd);
        std::vector<QueueEntry> legacy_entries;
        if (!read_ok || !parse_legacy_queue_text(text, legacy_entries)) {
            emit_diagnostic(state_dir, "queue-unreadable",
                            "legacy report queue unreadable or corrupt; preserved");
            return false;
        }
        for (auto entry : legacy_entries) {
            const std::string key = event_key(entry);
            if (existing_keys.find(key) != existing_keys.end()) continue;
            if (entry.uuid.empty()) {
                if (!valid_event_id(entry.id)) entry.id = make_event_id();
                while (existing_ids.find(entry.id) != existing_ids.end())
                    entry.id = make_event_id();
            } else if (!valid_event_id(entry.id)) {
                return false;
            }
            const fs::path target = queue_dir(state_dir) / event_file_name(entry.id);
            try {
                write_event_exclusive(target, entry);
            } catch (const std::exception &) {
                emit_diagnostic(state_dir, "queue-write-failed",
                                "legacy report migration write failed; old queue preserved");
                return false;
            }
            existing_keys.insert(key);
            existing_ids.insert(entry.id);
        }
        if (::unlink(legacy_main.c_str()) != 0 && errno != ENOENT) {
            emit_diagnostic(state_dir, "legacy-cleanup-failed",
                            "legacy report queue cleanup failed; old queue preserved");
            return false;
        }
        fsync_directory(state_dir);
    }

    const fs::path staged_dir = state_dir / kLegacyStagedDirName;
    DIR *staged = nullptr;
    const DirOpenStatus staged_status = open_directory_nofollow(staged_dir, staged);
    if (staged_status == DirOpenStatus::Missing) return true;
    if (staged_status == DirOpenStatus::Refused) {
        emit_diagnostic(state_dir, "staged-refused",
                        "legacy staged report directory is a symlink or non-directory; preserved");
        return false;
    }
    if (staged_status == DirOpenStatus::Error || !staged) {
        emit_diagnostic(state_dir, "staged-unreadable",
                        "legacy staged report directory unreadable; preserved");
        return false;
    }
    std::vector<std::string> staged_names;
    errno = 0;
    while (struct dirent *item = ::readdir(staged)) {
        const std::string name = item->d_name;
        if (name == "." || name == "..") continue;
        staged_names.push_back(name);
    }
    const int staged_read_error = errno;
    ::closedir(staged);
    if (staged_read_error != 0) {
        emit_diagnostic(state_dir, "staged-unreadable",
                        "legacy staged report directory unreadable; preserved");
        return false;
    }
    std::sort(staged_names.begin(), staged_names.end());
    std::vector<fs::path> removable;
    for (const auto &name : staged_names) {
        std::string id;
        if (!valid_json_record_name(name, id)) continue;
        const fs::path path = staged_dir / name;
        struct stat info {};
        if (::lstat(path.c_str(), &info) != 0) {
            if (errno == ENOENT) continue;
            emit_diagnostic(state_dir, "staged-unreadable",
                            "legacy staged report stat failed; preserved");
            return false;
        }
        if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) continue;
        QueueEntry entry;
        FileIdentity identity;
        const ReadEventStatus status = read_event_file(path, name, id, entry, identity);
        if (status == ReadEventStatus::Missing) continue;
        if (status == ReadEventStatus::Corrupt) {
            emit_diagnostic(state_dir, "invalid-staged",
                            "invalid legacy staged report ignored and preserved");
            continue;
        }
        if (status == ReadEventStatus::Ignored) continue;
        if (status == ReadEventStatus::IoError) {
            emit_diagnostic(state_dir, "staged-unreadable",
                            "legacy staged report unreadable; preserved");
            return false;
        }
        const std::string key = event_key(entry);
        if (existing_keys.find(key) == existing_keys.end()) {
            if (entry.uuid.empty()) {
                if (!valid_event_id(entry.id)) entry.id = make_event_id();
                while (existing_ids.find(entry.id) != existing_ids.end())
                    entry.id = make_event_id();
            } else if (!valid_event_id(entry.id)) {
                return false;
            }
            const fs::path target = queue_dir(state_dir) / event_file_name(entry.id);
            try {
                write_event_exclusive(target, entry);
            } catch (const std::exception &) {
                emit_diagnostic(state_dir, "queue-write-failed",
                                "legacy staged migration write failed; staged file preserved");
                return false;
            }
            existing_keys.insert(key);
            existing_ids.insert(entry.id);
        }
        removable.push_back(path);
    }
    for (const auto &path : removable) {
        if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
            emit_diagnostic(state_dir, "staged-cleanup-failed",
                            "legacy staged report cleanup failed; preserved");
            return false;
        }
    }
    if (!removable.empty()) {
        fsync_directory(staged_dir);
    }
    return true;
}

bool prepare_snapshot_locked(const fs::path &state_dir, ScanResult &result)
{
    ScanResult initial;
    if (!scan_queue_dir_locked(state_dir, true, initial, true)) {
        result = initial;
        result.io_error = true;
        return false;
    }
    const bool had_legacy = [&]() {
        std::error_code ec;
        if (fs::exists(state_dir / kLegacyQueueFileName, ec) && !ec) return true;
        if (fs::is_directory(state_dir / kLegacyStagedDirName, ec) && !ec) return true;
        return false;
    }();
    if (!migrate_legacy_locked(state_dir, initial)) {
        result = initial;
        result.io_error = true;
        result.had_issues = true;
        return false;
    }
    if (had_legacy) {
        ScanResult final;
        if (!scan_queue_dir_locked(state_dir, true, final, true)) {
            result = final;
            result.io_error = true;
            return false;
        }
        result = std::move(final);
        return true;
    }
    result = std::move(initial);
    return true;
}

long long current_epoch_seconds_ceiling()
{
    const auto now = std::chrono::system_clock::now();
    const auto whole = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const long long seconds = whole.time_since_epoch().count();
    return now > whole ? seconds + 1 : seconds;
}

std::string trim_ows(const std::string &value)
{
    size_t begin = 0;
    size_t end = value.size();
    auto is_ows = [](unsigned char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
    };
    while (begin < end && is_ows(static_cast<unsigned char>(value[begin]))) ++begin;
    while (end > begin && is_ows(static_cast<unsigned char>(value[end - 1]))) --end;
    return value.substr(begin, end - begin);
}

bool parse_http_date_epoch(const std::string &value, long long &epoch)
{
    const std::string text = trim_ows(value);
    if (text.empty()) return false;
    std::istringstream stream(text);
    std::vector<std::string> tokens;
    std::string token;
    while (stream >> token) tokens.push_back(token);
    if (tokens.empty()) return false;

    auto lowercase = [](const std::string &text_value) {
        std::string lower;
        lower.reserve(text_value.size());
        for (unsigned char ch : text_value)
            lower.push_back(static_cast<char>(std::tolower(ch)));
        return lower;
    };
    auto month_number = [&](const std::string &name) -> int {
        if (name.size() != 3) return 0;
        static const char *const kMonths[] = {"jan", "feb", "mar", "apr", "may", "jun",
                                              "jul", "aug", "sep", "oct", "nov", "dec"};
        const std::string lower = lowercase(name);
        for (int i = 0; i < 12; ++i)
            if (lower == kMonths[i]) return i + 1;
        return 0;
    };
    auto valid_weekday = [&](const std::string &name, bool full_name) -> bool {
        static const char *const kShortDays[] = {"mon", "tue", "wed", "thu",
                                                 "fri", "sat", "sun"};
        static const char *const kFullDays[] = {"monday",   "tuesday", "wednesday",
                                                "thursday", "friday",  "saturday",
                                                "sunday"};
        const std::string lower = lowercase(name);
        if (full_name) {
            for (const char *day : kFullDays)
                if (lower == day) return true;
            return false;
        }
        for (const char *day : kShortDays)
            if (lower == day) return true;
        return false;
    };
    auto all_digits = [](const std::string &text_value) {
        return !text_value.empty() &&
               std::all_of(text_value.begin(), text_value.end(),
                           [](unsigned char ch) { return ch >= '0' && ch <= '9'; });
    };
    auto parse_int = [&](const std::string &text_value, int &out) -> bool {
        if (!all_digits(text_value) || text_value.size() > 4) return false;
        out = std::atoi(text_value.c_str());
        return true;
    };
    auto parse_day = [&](const std::string &text_value, bool allow_single_digit,
                         int &out) -> bool {
        if (!all_digits(text_value)) return false;
        if (allow_single_digit) {
            if (text_value.size() < 1 || text_value.size() > 2) return false;
        } else if (text_value.size() != 2) {
            return false;
        }
        out = std::atoi(text_value.c_str());
        return true;
    };
    auto parse_time = [&](const std::string &text_value, int &hour, int &minute,
                          int &second) -> bool {
        if (text_value.size() != 8 || text_value[2] != ':' || text_value[5] != ':')
            return false;
        const std::string h = text_value.substr(0, 2);
        const std::string m = text_value.substr(3, 2);
        const std::string s = text_value.substr(6, 2);
        if (!all_digits(h) || !all_digits(m) || !all_digits(s)) return false;
        hour = std::atoi(h.c_str());
        minute = std::atoi(m.c_str());
        second = std::atoi(s.c_str());
        if (second == 60) second = 59;
        return hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 &&
               second >= 0 && second <= 59;
    };
    auto leap_year = [](int year) {
        return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    };
    auto valid_day = [&](int year, int month, int day) {
        static const int kDays[] = {31, 28, 31, 30, 31, 30,
                                    31, 31, 30, 31, 30, 31};
        if (month < 1 || month > 12 || day < 1) return false;
        int limit = kDays[month - 1];
        if (month == 2 && leap_year(year)) ++limit;
        return day <= limit;
    };
    auto to_epoch = [](int year, int month, int day, int hour, int minute,
                       int second) -> long long {
        int y = year - (month <= 2 ? 1 : 0);
        const int era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy =
            static_cast<unsigned>((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 +
                                  day - 1);
        const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        const long long days = static_cast<long long>(era) * 146097 + doe - 719468;
        return days * 86400LL + hour * 3600LL + minute * 60LL + second;
    };

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (tokens.size() == 6) {
        // IMF-fixdate: Sun, 06 Nov 1994 08:49:37 GMT
        if (tokens[0].size() != 4 || tokens[0].back() != ',') return false;
        if (!valid_weekday(tokens[0].substr(0, 3), false)) return false;
        if (!parse_day(tokens[1], false, day)) return false;
        month = month_number(tokens[2]);
        if (month == 0 || !parse_int(tokens[3], year) || tokens[3].size() != 4)
            return false;
        if (!parse_time(tokens[4], hour, minute, second)) return false;
        if (tokens[5] != "GMT") return false;
    } else if (tokens.size() == 4) {
        // RFC 850: Sunday, 06-Nov-94 08:49:37 GMT
        if (tokens[0].empty() || tokens[0].back() != ',') return false;
        if (!valid_weekday(tokens[0].substr(0, tokens[0].size() - 1), true))
            return false;
        const std::string &date = tokens[1];
        const size_t first = date.find('-');
        const size_t second_dash =
            first == std::string::npos ? std::string::npos : date.find('-', first + 1);
        if (first == std::string::npos || second_dash == std::string::npos ||
            date.find('-', second_dash + 1) != std::string::npos)
            return false;
        if (!parse_day(date.substr(0, first), false, day)) return false;
        month = month_number(date.substr(first + 1, second_dash - first - 1));
        const std::string yy = date.substr(second_dash + 1);
        if (month == 0 || yy.size() != 2 || !all_digits(yy)) return false;
        const int short_year = std::atoi(yy.c_str());
        year = short_year >= 70 ? 1900 + short_year : 2000 + short_year;
        if (!parse_time(tokens[2], hour, minute, second)) return false;
        if (tokens[3] != "GMT") return false;
    } else if (tokens.size() == 5) {
        // asctime: Sun Nov  6 08:49:37 1994
        if (!valid_weekday(tokens[0], false)) return false;
        month = month_number(tokens[1]);
        if (month == 0 || !parse_day(tokens[2], true, day)) return false;
        if (!parse_time(tokens[3], hour, minute, second)) return false;
        if (!parse_int(tokens[4], year) || tokens[4].size() != 4) return false;
    } else {
        return false;
    }
    if (year < 1970 || year > 9999 || !valid_day(year, month, day)) return false;
    epoch = to_epoch(year, month, day, hour, minute, second);
    return true;
}

bool parse_retry_after_value_impl(const std::string &value, long long now_epoch,
                                  long long &deadline_epoch)
{
    const std::string text = trim_ows(value);
    if (text.empty()) return false;
    const bool digits = std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return ch >= '0' && ch <= '9';
    });
    if (digits) {
        unsigned long long seconds = 0;
        for (char ch : text) {
            const unsigned long long digit = static_cast<unsigned long long>(ch - '0');
            if (seconds > (std::numeric_limits<unsigned long long>::max() - digit) / 10)
                return false;
            seconds = seconds * 10 + digit;
        }
        const long long safe_now = std::max<long long>(0, now_epoch);
        const long long wait =
            seconds == 0 ? 1
                         : (seconds > static_cast<unsigned long long>(
                                          std::numeric_limits<long long>::max() - safe_now - 1)
                                ? -1
                                : static_cast<long long>(seconds));
        if (wait < 0) return false;
        deadline_epoch = safe_now + wait;
        return true;
    }
    long long parsed = 0;
    if (!parse_http_date_epoch(text, parsed)) return false;
    if (parsed <= now_epoch) return false;
    deadline_epoch = parsed;
    return true;
}

[[maybe_unused]] bool resolve_retry_after_values(const std::vector<std::string> &values, long long now_epoch,
                                long long &deadline_epoch)
{
    bool found = false;
    long long best = 0;
    for (const auto &value : values) {
        long long candidate = 0;
        if (!parse_retry_after_value_impl(value, now_epoch, candidate)) continue;
        if (!found || candidate > best) {
            best = candidate;
            found = true;
        }
    }
    if (!found) return false;
    deadline_epoch = best;
    return true;
}

double random_jitter_unit() noexcept
{
    try {
        thread_local std::mt19937_64 generator([]() {
            std::random_device device;
            const auto now = static_cast<unsigned long long>(
                std::chrono::steady_clock::now().time_since_epoch().count());
            return std::mt19937_64::result_type(device()) ^
                   now ^ (static_cast<unsigned long long>(::getpid()) << 16);
        }());
        return static_cast<double>(generator()) /
               static_cast<double>(
                   std::numeric_limits<std::mt19937_64::result_type>::max());
    } catch (...) {
        // A failing random source must never skip retry backoff; fall back to
        // the deterministic base schedule without jitter.
        return 0.0;
    }
}

long long retry_delay_for_attempt(int attempts_after)
{
    return retry_backoff_delay_seconds(attempts_after, kDefaultBackoffMaxSeconds,
                                       random_jitter_unit());
}

long long next_attempt_after_failure(int attempts_after, long long now_ceiling)
{
    const long long delay = retry_delay_for_attempt(attempts_after);
    if (delay <= 0) return 0;
    if (now_ceiling > std::numeric_limits<long long>::max() - delay)
        return std::numeric_limits<long long>::max() - 1;
    return now_ceiling + delay;
}

#ifdef APPSTORE_USE_LIBCURL
struct TransportResult {
    bool completed = true;
    bool cancelled = false;
    DeliveryOutcome outcome = DeliveryOutcome::Retry;
    long status = 0;
    bool has_retry_after = false;
    long long retry_after_deadline = 0;
};

struct HeaderCollector {
    std::vector<std::string> retry_after;
};

size_t response_write_callback(char *data, size_t size, size_t nmemb, void *userdata)
{
    try {
        (void)data;
        (void)userdata;
        if (nmemb != 0 && size > static_cast<size_t>(-1) / nmemb) return 0;
        // The response body is not needed and is never stored or logged;
        // consume and discard every byte without a size cap so status
        // classification is independent of the response body.
        return size * nmemb;
    } catch (...) {
        return 0;
    }
}

size_t response_header_callback(char *data, size_t size, size_t nmemb, void *userdata)
{
    try {
        if (nmemb != 0 && size > static_cast<size_t>(-1) / nmemb) return 0;
        const size_t bytes = size * nmemb;
        auto *collector = static_cast<HeaderCollector *>(userdata);
        if (!collector) return bytes;
        std::string line(data, bytes);
        if (line.rfind("HTTP/", 0) == 0) {
            // Start of a new response header block (for example after 100
            // Continue): only the final response's Retry-After values matter.
            collector->retry_after.clear();
            return bytes;
        }
        const size_t colon = line.find(':');
        if (colon == std::string::npos) return bytes;
        std::string key = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        const std::string lower_key = [&]() {
            std::string lower;
            lower.reserve(key.size());
            for (unsigned char ch : key)
                lower.push_back(static_cast<char>(std::tolower(ch)));
            return lower;
        }();
        if (lower_key == "retry-after")
            collector->retry_after.push_back(trim_ows(value));
        return bytes;
    } catch (...) {
        // Exceptions must never cross the C callback boundary; abort the
        // transfer so the attempt is recorded as a retryable failure.
        return 0;
    }
}

bool ensure_curl_global_init()
{
    static const bool ready =
        curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    return ready;
}

TransportResult post_payload(const ReportConfig &config, const std::string &payload,
                             long long timeout_ms, const std::atomic<bool> *cancel)
{
    TransportResult transport;
    transport.outcome = DeliveryOutcome::Retry;
    if (!ensure_curl_global_init()) return transport;
    CURL *curl = curl_easy_init();
    if (!curl) return transport;
    struct curl_slist *headers = nullptr;
    CURLM *multi = nullptr;
    bool handle_added = false;
    auto cleanup = [&]() {
        if (multi && handle_added && curl) curl_multi_remove_handle(multi, curl);
        handle_added = false;
        if (headers) {
            curl_slist_free_all(headers);
            headers = nullptr;
        }
        if (curl) {
            curl_easy_cleanup(curl);
            curl = nullptr;
        }
        if (multi) {
            curl_multi_cleanup(multi);
            multi = nullptr;
        }
    };
    auto fail = [&]() -> TransportResult {
        cleanup();
        return transport;
    };
    struct curl_slist *first =
        curl_slist_append(nullptr, "Content-Type: application/json");
    if (!first) return fail();
    struct curl_slist *next = curl_slist_append(first, "Expect:");
    if (!next) {
        headers = first;
        return fail();
    }
    headers = next;
    const long bounded_ms = static_cast<long>(std::max<long long>(1, timeout_ms));
    const long connect_ms = std::min(3000L, bounded_ms);
    if (curl_easy_setopt(curl, CURLOPT_URL, config.endpoint.c_str()) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_POST, 1L) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.data()) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(payload.size())) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK) return fail();
#if LIBCURL_VERSION_NUM >= 0x075500
    if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK) return fail();
    if (curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https") != CURLE_OK)
        return fail();
#else
    if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                         static_cast<long>(CURLPROTO_HTTPS)) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS,
                         static_cast<long>(CURLPROTO_HTTPS)) != CURLE_OK)
        return fail();
#endif
    if (curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_ms) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, bounded_ms) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_USERAGENT, kReportUserAgent) != CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &response_write_callback) !=
        CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_WRITEDATA, static_cast<void *>(nullptr)) !=
        CURLE_OK)
        return fail();
    HeaderCollector header_collector;
    if (curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &response_header_callback) !=
        CURLE_OK)
        return fail();
    if (curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_collector) != CURLE_OK)
        return fail();
    if (!config.ca_bundle.empty() &&
        curl_easy_setopt(curl, CURLOPT_CAINFO, config.ca_bundle.c_str()) != CURLE_OK)
        return fail();
    multi = curl_multi_init();
    if (!multi) return fail();
    if (curl_multi_add_handle(multi, curl) != CURLM_OK) return fail();
    handle_added = true;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(bounded_ms);
    bool completed = false;
    bool cancelled = false;
    CURLcode result = CURLE_OK;
    int running = 0;
    while (!completed) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }
        const CURLMcode perform = curl_multi_perform(multi, &running);
        int messages = 0;
        while (CURLMsg *message = curl_multi_info_read(multi, &messages)) {
            if (message->msg == CURLMSG_DONE && message->easy_handle == curl) {
                result = message->data.result;
                completed = true;
                break;
            }
        }
        if (completed) break;
        if (perform != CURLM_OK) {
            result = CURLE_COULDNT_CONNECT;
            completed = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            result = CURLE_OPERATION_TIMEDOUT;
            completed = true;
            break;
        }
        const long long remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const long poll_ms =
            static_cast<long>(std::min<long long>(kCancelPollMs, std::max<long long>(1, remaining_ms)));
        const CURLMcode poll = curl_multi_poll(multi, nullptr, 0, poll_ms, nullptr);
        if (poll != CURLM_OK) {
            result = CURLE_COULDNT_CONNECT;
            completed = true;
            break;
        }
    }
    long status = 0;
    if (completed && result == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    cleanup();
    if (cancelled) {
        transport.completed = false;
        transport.cancelled = true;
        return transport;
    }
    if (result != CURLE_OK) {
        transport.outcome = DeliveryOutcome::Retry;
        return transport;
    }
    transport.status = status;
    transport.outcome = classify_http_status(status);
    if ((status == 429 || status == 503) && !header_collector.retry_after.empty()) {
        long long deadline = 0;
        if (resolve_retry_after_values(header_collector.retry_after,
                                       current_epoch_seconds_ceiling(), deadline)) {
            transport.has_retry_after = true;
            transport.retry_after_deadline = deadline;
        }
    }
    return transport;
}
#else
struct TransportResult {
    bool completed = true;
    bool cancelled = false;
    DeliveryOutcome outcome = DeliveryOutcome::Retry;
    long status = 0;
    bool has_retry_after = false;
    long long retry_after_deadline = 0;
};

TransportResult post_payload(const ReportConfig &, const std::string &, long long,
                             const std::atomic<bool> *)
{
    return TransportResult();
}
#endif

// Legacy entries written before the UUID contract have no `uuid` field.  New
// entries validate and persist the application UUID for local queue identity,
// but every HTTP request uses the original three-field body
// (schema_version, device_hash, package): report endpoints reject the extra
// `uuid` field.
bool build_legacy_install_payload_impl(const std::string &device_hash,
                                       const std::string &package,
                                       std::string &payload)
{
    payload.clear();
    if (!valid_hash(device_hash) || !valid_debian_package_name(package)) return false;
    const json body = {{"schema_version", 1},
                       {"device_hash", device_hash},
                       {"package", package}};
    payload = body.dump();
    if (payload.empty() || payload.size() > kMaxPayloadBytes) {
        payload.clear();
        return false;
    }
    return true;
}

bool build_entry_payload_impl(const QueueEntry &entry, std::string &payload)
{
    payload.clear();
    if (!valid_event_id(entry.id) || !valid_hash(entry.device_hash) ||
        !valid_debian_package_name(entry.package))
        return false;
    if (entry.uuid.empty())
        return build_legacy_install_payload_impl(entry.device_hash, entry.package,
                                                 payload);
    if (!valid_app_uuid(entry.uuid) || entry.id != entry.uuid) return false;
    return build_install_payload(entry.device_hash, entry.package, entry.uuid,
                                 payload);
}

RecordOutcome publish_uuid_event_impl(const fs::path &state_dir,
                                      const QueueEntry &entry)
{
    const fs::path dir = queue_dir(state_dir);
    const fs::path target = dir / event_file_name(entry.id);
    const std::string key = event_key(entry);
    struct stat info {};
    if (::lstat(target.c_str(), &info) == 0) {
        if (S_ISREG(info.st_mode) && !S_ISLNK(info.st_mode)) {
            QueueEntry existing;
            FileIdentity identity;
            if (read_event_file(target, target.filename().string(), entry.id,
                                existing, identity) == ReadEventStatus::Ok &&
                event_key(existing) == key)
                return RecordOutcome::Enqueued;
        }
        emit_diagnostic(state_dir, "uuid-path-occupied",
                        "application uuid record path occupied; event not persisted");
        return RecordOutcome::Skipped;
    }
    if (errno != ENOENT) {
        emit_diagnostic(state_dir, "queue-write-failed",
                        "report record path unavailable; event not persisted");
        return RecordOutcome::Skipped;
    }
    try {
        write_event_exclusive(target, entry);
    } catch (...) {
        QueueEntry existing;
        FileIdentity identity;
        if (::lstat(target.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
            !S_ISLNK(info.st_mode) &&
            read_event_file(target, target.filename().string(), entry.id,
                            existing, identity) == ReadEventStatus::Ok &&
            event_key(existing) == key)
            return RecordOutcome::Enqueued;
        emit_diagnostic(state_dir, "uuid-path-occupied",
                        "application uuid record path occupied; event not persisted");
        return RecordOutcome::Skipped;
    }
    return RecordOutcome::Staged;
}

}  // namespace

bool valid_debian_package_name(const std::string &package)
{
    if (package.size() < 2 || package.size() > 255) return false;
    const unsigned char first = static_cast<unsigned char>(package.front());
    if (!(std::islower(first) || std::isdigit(first))) return false;
    return std::all_of(package.begin(), package.end(), [](unsigned char ch) {
        return std::islower(ch) || std::isdigit(ch) || ch == '+' || ch == '-' || ch == '.';
    });
}

bool normalize_app_uuid(const std::string &raw, std::string &normalized)
{
    return normalize_app_uuid_impl(raw, normalized);
}

bool valid_app_uuid(const std::string &uuid)
{
    std::string normalized;
    return normalize_app_uuid_impl(uuid, normalized) && normalized == uuid;
}

bool resolve_configured_endpoint(std::string &endpoint)
{
    endpoint.clear();
    const char *raw_url = std::getenv(kInstallReportUrlEnv);
    if (!raw_url) {
        endpoint = kProductionEndpoint;
        return true;
    }
    if (!raw_url[0]) return false;
    return normalize_report_url(raw_url, endpoint);
}

bool is_production_endpoint(const std::string &endpoint)
{
    const std::string scheme = "https://";
    if (endpoint.rfind(scheme, 0) != 0) return false;
    const std::string remainder = endpoint.substr(scheme.size());
    const size_t slash = remainder.find('/');
    if (slash == std::string::npos) return false;
    if (remainder.substr(slash) != kInstallationsPath) return false;
    std::string authority = remainder.substr(0, slash);
    if (authority.find('@') != std::string::npos) return false;
    std::string host = authority;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        const std::string port = authority.substr(colon + 1);
        host = authority.substr(0, colon);
        if (port.empty() ||
            !std::all_of(port.begin(), port.end(), [](unsigned char ch) {
                return ch >= '0' && ch <= '9';
            }))
            return false;
        long value = 0;
        for (unsigned char ch : port) {
            value = value * 10 + static_cast<long>(ch - '0');
            if (value > 65535) return false;
        }
        if (value != 443) return false;
    }
    std::string lower;
    lower.reserve(host.size());
    for (unsigned char ch : host)
        lower.push_back(static_cast<char>(std::tolower(ch)));
    return lower == "stats.cardputer.cc";
}

bool queue_entry_sendable(const std::string &endpoint, int hash_version)
{
    if (!is_production_endpoint(endpoint)) return true;
    return hash_version == kDeviceHashVersion;
}

bool normalize_report_url(const std::string &raw, std::string &endpoint)
{
    endpoint.clear();
    if (raw.empty() || raw.size() > 1024) return false;
    const std::string scheme = "https://";
    if (raw.rfind(scheme, 0) != 0) return false;
    for (unsigned char ch : raw) {
        if (ch <= 0x20 || ch == 0x7f) return false;
    }
    const std::string remainder = raw.substr(scheme.size());
    if (remainder.empty()) return false;
    if (remainder.find('?') != std::string::npos || remainder.find('#') != std::string::npos)
        return false;
    const size_t slash = remainder.find('/');
    std::string authority = slash == std::string::npos ? remainder : remainder.substr(0, slash);
    const std::string path = slash == std::string::npos ? "" : remainder.substr(slash);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    for (unsigned char ch : authority) {
        const bool allowed = std::isalnum(ch) || ch == '.' || ch == '-' || ch == ':' ||
                             ch == '[' || ch == ']';
        if (!allowed) return false;
    }
    if (authority.front() == ':' || authority.back() == ':') return false;
    for (char &ch : authority)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (authority.front() == '.' || authority.back() == '.' ||
        authority.find("..") != std::string::npos)
        return false;
    const size_t colon = authority.rfind(':');
    std::string host = authority;
    std::string canonical_authority = authority;
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        host = authority.substr(0, colon);
        const std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5 ||
            !std::all_of(port.begin(), port.end(), [](unsigned char ch) { return std::isdigit(ch); }))
            return false;
        const long value = std::strtol(port.c_str(), nullptr, 10);
        if (value < 1 || value > 65535) return false;
        // Canonicalize the authority: drop the HTTPS default port 443 and strip
        // leading zeros from any other port, so equivalent URLs share one
        // endpoint identity for queue isolation and production guards.
        if (value == 443)
            canonical_authority = host;
        else
            canonical_authority = host + ":" + std::to_string(value);
    }
    if (host.empty() || host.front() == '-' || host.back() == '-' ||
        host.find("..") != std::string::npos)
        return false;
    if (authority.find('[') == std::string::npos) {
        size_t label_start = 0;
        while (label_start <= host.size()) {
            const size_t dot = host.find('.', label_start);
            const size_t label_end = dot == std::string::npos ? host.size() : dot;
            if (label_end == label_start) return false;
            if (host[label_start] == '-' || host[label_end - 1] == '-') return false;
            if (dot == std::string::npos) break;
            label_start = dot + 1;
        }
    }
    if (path.empty() || path == "/")
        endpoint = "https://" + canonical_authority + kInstallationsPath;
    else if (path == kInstallationsPath)
        endpoint = "https://" + canonical_authority + kInstallationsPath;
    else
        return false;
    return endpoint.size() <= 1024;
}

bool parse_serial_text(const std::string &raw, std::string &normalized)
{
    normalized.clear();
    size_t begin = 0;
    size_t end = raw.size();
    auto trim_end_char = [](unsigned char ch) {
        return ch == '\0' || std::isspace(ch) != 0;
    };
    auto trim_begin_char = [](unsigned char ch) { return std::isspace(ch) != 0; };
    // Only trailing NUL/CR/LF and surrounding whitespace are normalized away;
    // a leading or internal NUL is an abnormal serial and is rejected.
    while (end > begin && trim_end_char(static_cast<unsigned char>(raw[end - 1]))) --end;
    while (begin < end && trim_begin_char(static_cast<unsigned char>(raw[begin]))) ++begin;
    if (end - begin != 16) return false;
    std::string value;
    value.reserve(16);
    bool all_zero = true;
    for (size_t i = begin; i < end; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        char lower = static_cast<char>(ch);
        if (ch >= 'A' && ch <= 'F') lower = static_cast<char>(ch - 'A' + 'a');
        const bool hex = (lower >= '0' && lower <= '9') || (lower >= 'a' && lower <= 'f');
        if (!hex) return false;
        if (lower != '0') all_zero = false;
        value.push_back(lower);
    }
    if (all_zero) return false;
    const bool all_same = std::all_of(value.begin(), value.end(),
                                      [&](char ch) { return ch == value.front(); });
    if (all_same) return false;
    static const char *const kPlaceholderSerials[] = {
        "deadbeefdeadbeef", "0123456789abcdef", "1234567890abcdef",
        "deadbeefcafebabe", "cafebabedeadbeef", "00000000ffffffff",
        "ffffffff00000000", "1234567812345678",
    };
    for (const char *placeholder : kPlaceholderSerials)
        if (value == placeholder) return false;
    normalized = std::move(value);
    return true;
}

bool parse_cpuinfo_serial(const std::string &cpuinfo, std::string &normalized)
{
    normalized.clear();
    std::istringstream lines(cpuinfo);
    std::string line;
    while (std::getline(lines, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
        size_t begin = 0;
        while (begin < key.size() && std::isspace(static_cast<unsigned char>(key[begin]))) ++begin;
        key.erase(0, begin);
        if (key != "Serial") continue;
        return parse_serial_text(line.substr(colon + 1), normalized);
    }
    return false;
}

bool read_device_serial(std::string &normalized)
{
    normalized.clear();
    const char *override_path = std::getenv(kInstallReportSerialFileEnv);
    if (override_path && override_path[0]) {
        std::string raw;
        if (!read_limited_file(fs::path(override_path), raw, kMaxSerialFileBytes)) return false;
        return parse_serial_text(raw, normalized);
    }
    std::string raw;
    if (read_limited_file("/proc/device-tree/serial-number", raw, kMaxSerialFileBytes) &&
        parse_serial_text(raw, normalized))
        return true;
    raw.clear();
    if (read_limited_file("/proc/cpuinfo", raw, kMaxCpuinfoBytes) &&
        parse_cpuinfo_serial(raw, normalized))
        return true;
    return false;
}

std::string sha256_hex(const std::string &value)
{
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    if (!context) return "";
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                    EVP_DigestUpdate(context, value.data(), value.size()) == 1 &&
                    EVP_DigestFinal_ex(context, digest, &digest_size) == 1;
    EVP_MD_CTX_free(context);
    if (!ok || digest_size != 32) return "";
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < digest_size; ++i)
        out << std::setw(2) << static_cast<unsigned>(digest[i]);
    return out.str();
}

std::string device_hash_from_serial(const std::string &normalized_serial)
{
    std::string normalized;
    if (!parse_serial_text(normalized_serial, normalized)) return "";
    return sha256_hex("cardputerzero-store:device:v1:" + normalized);
}

bool parse_retry_after_header(const std::string &value, long long now_epoch,
                              long long &deadline_epoch)
{
    return parse_retry_after_value_impl(value, now_epoch, deadline_epoch);
}

long long retry_backoff_delay_seconds(int attempts_after, int max_seconds,
                                      double jitter_unit)
{
    static const long long kIntervals[] = {30,   120,   600,  1200, 2400,
                                           4800, 9600, 19200, 38400, 43200};
    constexpr size_t kCount = sizeof(kIntervals) / sizeof(kIntervals[0]);
    if (attempts_after <= 0) return 0;
    const size_t index =
        std::min<size_t>(static_cast<size_t>(attempts_after - 1), kCount - 1);
    long long delay = kIntervals[index];
    if (jitter_unit >= 0.0) {
        const double unit = std::min(1.0, std::max(0.0, jitter_unit));
        delay += static_cast<long long>(static_cast<double>(delay) * 0.2 * unit);
    }
    const long long cap =
        max_seconds > 0 ? max_seconds : kDefaultBackoffMaxSeconds;
    if (delay > cap) delay = cap;
    return delay > 0 ? delay : 1;
}

bool build_install_payload(const std::string &device_hash, const std::string &package,
                           const std::string &app_uuid, std::string &payload)
{
    payload.clear();
    if (!valid_hash(device_hash) || !valid_debian_package_name(package)) return false;
    // The application UUID is still validated and used for local queue
    // identity, but the report endpoint only accepts the three legacy fields.
    std::string uuid;
    if (!normalize_app_uuid_impl(app_uuid, uuid)) return false;
    (void)uuid;
    const json body = {{"schema_version", 1},
                       {"device_hash", device_hash},
                       {"package", package}};
    payload = body.dump();
    if (payload.empty() || payload.size() > kMaxPayloadBytes) {
        payload.clear();
        return false;
    }
    return true;
}

DeliveryOutcome classify_http_status(long status)
{
    if (status >= 200 && status < 300) return DeliveryOutcome::Delivered;
    if (status <= 0) return DeliveryOutcome::Retry;
    if (status == 403 || status == 408 || status == 429 || status >= 500)
        return DeliveryOutcome::Retry;
    // Remaining 4xx responses and redirects (never followed) are permanent
    // invalid requests; 400/413/415/422 explicitly drop the pending entry.
    return DeliveryOutcome::Permanent;
}


bool queue_entry_matches_endpoint(const QueueEntry &entry, const std::string &endpoint)
{
    if (entry.endpoint != endpoint) return false;
    return queue_entry_sendable(endpoint, entry.hash_version);
}

PendingOutcome make_failure_outcome(const EventFile &event,
                                    const TransportResult &transport,
                                    const fs::path &state_dir)
{
    const QueueEntry &entry = event.entry;
    PendingOutcome record;
    record.id = entry.id;
    record.uuid = entry.uuid;
    record.endpoint = entry.endpoint;
    record.device_hash = entry.device_hash;
    record.package = entry.package;
    record.outcome = transport.outcome;
    record.base_attempts = entry.attempts;
    record.hash_version = entry.hash_version;
    record.source = event.identity;
    if (transport.outcome == DeliveryOutcome::Retry) {
        record.attempts_after = std::min(entry.attempts + 1, 1000000);
        const bool use_retry_after =
            (transport.status == 429 || transport.status == 503) &&
            transport.has_retry_after;
        if (use_retry_after) {
            record.next_attempt_at = transport.retry_after_deadline;
        } else {
            // Compute the deadline from the failure instant, rounding up to
            // whole Unix seconds so a positive backoff waits at least its full
            // configured delay; backoff=0 still yields next_attempt_at=0.
            record.next_attempt_at = next_attempt_after_failure(
                record.attempts_after, current_epoch_seconds_ceiling());
        }
        if (transport.status == 403) {
            emit_diagnostic(state_dir, "http-403",
                            "HTTP 403 from report endpoint; retrying with backoff");
        }
    } else {
        record.attempts_after = entry.attempts;
        if (transport.outcome == DeliveryOutcome::Permanent) {
            record.reject_reason = "permanent HTTP status " +
                                   std::to_string(transport.status);
            emit_diagnostic(state_dir, "permanent-" + std::to_string(transport.status),
                            "permanent HTTP status " + std::to_string(transport.status) +
                                "; report moved to rejected quarantine");
        }
    }
    return record;
}

PendingOutcome make_invalid_entry_outcome(const EventFile &event, const fs::path &state_dir,
                                          const std::string &reason)
{
    const QueueEntry &entry = event.entry;
    PendingOutcome record;
    record.id = entry.id;
    record.uuid = entry.uuid;
    record.endpoint = entry.endpoint;
    record.device_hash = entry.device_hash;
    record.package = entry.package;
    record.outcome = DeliveryOutcome::Permanent;
    record.base_attempts = entry.attempts;
    record.attempts_after = entry.attempts;
    record.hash_version = entry.hash_version;
    record.reject_reason = reason;
    record.source = event.identity;
    emit_diagnostic(state_dir, "invalid-queued-entry",
                    "invalid queued report entry quarantined: " + reason);
    return record;
}

enum class OutcomeApplyStatus {
    Applied,
    Busy,
    Error,
};

// Applies one delivery outcome to its exact per-record file.  The source file
// identity/content must still match the snapshot that produced the HTTP
// response, so a concurrently replaced record with the same filename is never
// deleted or overwritten.  Delivered removes the file (2xx only), Permanent
// moves the original file to the rejected quarantine, and Retry atomically
// updates attempts/next_attempt_at while preserving the original id and other
// fields.  Caller must not hold the queue mutation lock.
OutcomeApplyStatus apply_single_outcome(const fs::path &state_dir,
                                        const PendingOutcome &outcome,
                                        bool &resolved)
{
    resolved = false;
    if (!valid_event_id(outcome.id)) return OutcomeApplyStatus::Error;
    const LockAttempt lock = try_acquire_report_lock(state_dir / kQueueLockName);
    if (lock.status == LockAttemptStatus::Busy) return OutcomeApplyStatus::Busy;
    if (lock.status != LockAttemptStatus::Acquired) return OutcomeApplyStatus::Error;
    const int lock_fd = lock.fd;
    OutcomeApplyStatus status = OutcomeApplyStatus::Error;
    try {
        const fs::path path = queue_dir(state_dir) / event_file_name(outcome.id);
        struct stat info {};
        if (::lstat(path.c_str(), &info) != 0) {
            if (errno == ENOENT) {
                resolved = true;
                release_report_lock(lock_fd);
                return OutcomeApplyStatus::Applied;
            }
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Error;
        }
        if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode) ||
            !outcome.source.matches(info)) {
            // The record was concurrently replaced/removed; leave the new
            // record untouched and treat this outcome as resolved.
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        QueueEntry current;
        FileIdentity current_identity;
        const ReadEventStatus read_status =
            read_event_file(path, path.filename().string(), outcome.id, current,
                            current_identity);
        if (read_status == ReadEventStatus::Missing) {
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        if (read_status != ReadEventStatus::Ok) {
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Error;
        }
        if (current.id != outcome.id || current.uuid != outcome.uuid ||
            current.endpoint != outcome.endpoint ||
            current.device_hash != outcome.device_hash ||
            current.package != outcome.package ||
            current.hash_version != outcome.hash_version) {
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        if (outcome.outcome == DeliveryOutcome::Delivered) {
            if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
                release_report_lock(lock_fd);
                return OutcomeApplyStatus::Error;
            }
            fsync_directory(path.parent_path());
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        if (outcome.outcome == DeliveryOutcome::Permanent) {
            const std::string reason = outcome.reject_reason.empty()
                                           ? "permanent rejection"
                                           : outcome.reject_reason;
            if (!move_to_rejected_locked(state_dir, path, path.filename().string(),
                                         reason)) {
                release_report_lock(lock_fd);
                return OutcomeApplyStatus::Error;
            }
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        if (current.attempts != outcome.base_attempts) {
            // Another writer already persisted a result for this record; keep
            // the newer attempts/deadline instead of double-advancing.
            resolved = true;
            release_report_lock(lock_fd);
            return OutcomeApplyStatus::Applied;
        }
        current.attempts = outcome.attempts_after;
        current.next_attempt_at = outcome.next_attempt_at;
        write_event_replace(path, current);
        resolved = true;
        release_report_lock(lock_fd);
        return OutcomeApplyStatus::Applied;
    } catch (...) {
        status = OutcomeApplyStatus::Error;
    }
    release_report_lock(lock_fd);
    return status;
}

bool apply_outcome_with_retry(const fs::path &state_dir,
                              const PendingOutcome &outcome,
                              long long deadline_ms,
                              const std::atomic<bool> *cancel)
{
    for (;;) {
        if (cancel && cancel->load(std::memory_order_acquire)) return false;
        bool resolved = false;
        const OutcomeApplyStatus status =
            apply_single_outcome(state_dir, outcome, resolved);
        if (status == OutcomeApplyStatus::Applied) return true;
        const long long now_ms = monotonic_milliseconds();
        if (deadline_ms >= 0 && now_ms >= deadline_ms) return false;
        long long sleep_ms = kWritebackLockRetryMs;
        if (deadline_ms >= 0)
            sleep_ms = std::min<long long>(sleep_ms,
                                           std::max<long long>(1, deadline_ms - now_ms));
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
}

bool quarantine_event_locked(const fs::path &state_dir, const EventFile &event,
                             const std::string &reason)
{
    struct stat info {};
    if (::lstat(event.path.c_str(), &info) != 0) {
        if (errno == ENOENT) return true;
        return false;
    }
    if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) return true;
    if (!event.identity.matches(info)) return true;
    return move_to_rejected_locked(state_dir, event.path, event.filename, reason);
}

struct StopAnalysis {
    bool matching_retryable = false;
    bool error = false;
};

StopAnalysis analyze_events_for_stop_locked(const fs::path &state_dir,
                                            const ReportConfig &config,
                                            ScanResult &scan)
{
    StopAnalysis analysis;
    for (const auto &event : scan.events) {
        const QueueEntry &entry = event.entry;
        if (entry.endpoint != config.endpoint) continue;
        if (!queue_entry_sendable(config.endpoint, entry.hash_version)) {
            emit_diagnostic(state_dir, "legacy-official",
                            "legacy untagged queue entry not sent to production endpoint; "
                            "preserved");
            continue;
        }
        std::string payload;
        if (!build_entry_payload_impl(entry, payload)) {
            if (!quarantine_event_locked(state_dir, event,
                                         "invalid queued report entry")) {
                analysis.error = true;
            }
            continue;
        }
        analysis.matching_retryable = true;
    }
    return analysis;
}

bool run_systemctl(const fs::path &state_dir, const ReportConfig &config,
                   const std::string &action)
{
    std::string program;
    const char *fake = std::getenv(kTestSystemctlEnv);
    if (test_systemctl_seam_active(state_dir, config) && fake && fake[0]) {
        program = fake;
    } else if (::access("/usr/bin/systemctl", X_OK) == 0) {
        program = "/usr/bin/systemctl";
    } else if (::access("/bin/systemctl", X_OK) == 0) {
        program = "/bin/systemctl";
    } else {
        program = "systemctl";
    }
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    posix_spawnattr_init(&attributes);
    bool actions_ok = true;
    const char *devnull = "/dev/null";
    if (posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, devnull, O_RDONLY, 0) != 0)
        actions_ok = false;
    if (posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, devnull, O_WRONLY, 0) != 0)
        actions_ok = false;
    if (posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, devnull, O_WRONLY, 0) != 0)
        actions_ok = false;
    if (!actions_ok) {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        emit_diagnostic(state_dir, "systemctl-" + action,
                        "systemd user timer command setup failed");
        return false;
    }
    char *const argv[] = {
        const_cast<char *>(program.c_str()),
        const_cast<char *>("--user"),
        const_cast<char *>("--no-block"),
        const_cast<char *>(action.c_str()),
        const_cast<char *>("appstore.timer"),
        nullptr,
    };
    pid_t pid = -1;
    const bool absolute = !program.empty() && program[0] == '/';
    const int spawn_result =
        absolute ? posix_spawn(&pid, program.c_str(), &actions, &attributes, argv, environ)
                 : posix_spawnp(&pid, program.c_str(), &actions, &attributes, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if (spawn_result != 0 || pid <= 0) {
        emit_diagnostic(state_dir, "systemctl-" + action,
                        "systemd user timer command failed to start");
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kSystemctlWaitMs);
    int status = 0;
    bool exited = false;
    for (;;) {
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) {
            exited = true;
            break;
        }
        if (waited < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool ok = exited && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) {
        emit_diagnostic(state_dir, "systemctl-" + action,
                        "systemd user timer command failed; reporting fallback or retry applies");
    }
    return ok;
}

void tick_maybe_stop_timer(const fs::path &state_dir, const ReportConfig &config)
{
    const LockAttempt lock = try_acquire_report_lock(state_dir / kQueueLockName);
    if (lock.status != LockAttemptStatus::Acquired) {
        if (lock.status == LockAttemptStatus::Error) {
            emit_diagnostic(state_dir, "queue-lock-failed",
                            "report queue lock failed; timer left active");
        }
        return;
    }
    const int lock_fd = lock.fd;
    try {
        ScanResult scan;
        if (!prepare_snapshot_locked(state_dir, scan)) {
            release_report_lock(lock_fd);
            return;
        }
        if (scan.preserve_timer) {
            release_report_lock(lock_fd);
            return;
        }
        const StopAnalysis analysis =
            analyze_events_for_stop_locked(state_dir, config, scan);
        if (analysis.error || analysis.matching_retryable) {
            release_report_lock(lock_fd);
            return;
        }
        if (!run_systemctl(state_dir, config, "stop")) {
            release_report_lock(lock_fd);
            return;
        }
        // Re-check after issuing stop while still holding the queue mutation
        // lock.  Any event that arrived during/after stop (including a
        // lock-busy independent write) must restart the timer; uncertainty
        // after stop restarts it as well so work is not stranded.
        bool start_needed = false;
        ScanResult after;
        if (!prepare_snapshot_locked(state_dir, after)) {
            start_needed = true;
        } else if (after.preserve_timer) {
            start_needed = true;
        } else {
            const StopAnalysis after_analysis =
                analyze_events_for_stop_locked(state_dir, config, after);
            if (after_analysis.error || after_analysis.matching_retryable)
                start_needed = true;
        }
        if (start_needed) {
            if (!run_systemctl(state_dir, config, "start")) {
                emit_diagnostic(state_dir, "systemctl-start",
                                "timer restart after post-stop recheck failed");
            }
        }
    } catch (...) {
        emit_diagnostic(state_dir, "tick-stop-error",
                        "report timer stop check failed; timer left active");
    }
    release_report_lock(lock_fd);
}

struct FlushPassResult {
    bool safe_to_stop = true;
    bool flush_lock_busy = false;
};

FlushPassResult flush_pass(const fs::path &state_dir, const std::atomic<bool> *cancel,
                           long long budget_ms, size_t max_entries, bool tick_mode,
                           const ReportConfig &config, bool timer_managed)
{
    FlushPassResult result;
    if (!config.enabled) return result;
    {
        std::error_code dir_ec;
        fs::create_directories(state_dir, dir_ec);
        if (dir_ec && !fs::is_directory(state_dir)) {
            emit_diagnostic(state_dir, "queue-dir-failed",
                            "report state directory unavailable; queue preserved");
            result.safe_to_stop = false;
            return result;
        }
    }
    const LockAttempt flush_attempt =
        try_acquire_report_lock(state_dir / kFlushLockName);
    if (flush_attempt.status == LockAttemptStatus::Busy) {
        result.flush_lock_busy = true;
        result.safe_to_stop = false;
        return result;
    }
    if (flush_attempt.status == LockAttemptStatus::Error) {
        result.safe_to_stop = false;
        emit_diagnostic(state_dir, "flush-lock-failed",
                        "report flush lock could not be opened; retrying");
        return result;
    }
    const int flush_fd = flush_attempt.fd;
    try {
        const auto start_time = std::chrono::steady_clock::now();
        const auto deadline = start_time + std::chrono::milliseconds(std::max<long long>(0, budget_ms));
        auto acquire_snapshot = [&](ScanResult &snapshot) -> bool {
            const LockAttempt queue_lock =
                try_acquire_report_lock(state_dir / kQueueLockName);
            if (queue_lock.status != LockAttemptStatus::Acquired) {
                if (queue_lock.status == LockAttemptStatus::Error) {
                    emit_diagnostic(state_dir, "queue-lock-failed",
                                    "report queue lock failed; preserved");
                }
                result.safe_to_stop = false;
                return false;
            }
            const int queue_fd = queue_lock.fd;
            const bool ok = prepare_snapshot_locked(state_dir, snapshot);
            release_report_lock(queue_fd);
            if (!ok) {
                emit_diagnostic(state_dir, "queue-unreadable",
                                "report queue unreadable or corrupt; preserved");
                result.safe_to_stop = false;
                return false;
            }
            if (snapshot.io_error) {
                result.safe_to_stop = false;
                return false;
            }
            return true;
        };
        if (tick_mode) {
            // A oneshot service that is already activating is not retriggered
            // by a timer restart, so keep rescanning for newly arrived due
            // records until a fresh pass has no new actionable work.  Every
            // record id is processed at most once in this tick (including
            // failed write-backs, replaced same-id files and merged
            // duplicates); future deadlines are skipped and do not cause a
            // loop.
            std::set<std::string> handled_ids;
            for (;;) {
                if (cancel && cancel->load(std::memory_order_acquire)) {
                    result.safe_to_stop = false;
                    break;
                }
                ScanResult snapshot;
                if (!acquire_snapshot(snapshot)) break;
                if (snapshot.preserve_timer) result.safe_to_stop = false;
                for (const auto &id : snapshot.suppressed_ids)
                    handled_ids.insert(id);
                const long long now = static_cast<long long>(std::time(nullptr));
                std::vector<const EventFile *> due;
                bool acted = false;
                for (const auto &event : snapshot.events) {
                    const QueueEntry &entry = event.entry;
                    if (handled_ids.find(entry.id) != handled_ids.end()) continue;
                    if (entry.endpoint != config.endpoint) continue;
                    if (!queue_entry_sendable(config.endpoint, entry.hash_version)) {
                        emit_diagnostic(state_dir, "legacy-official",
                                        "legacy untagged queue entry not sent to production endpoint; "
                                        "preserved");
                        continue;
                    }
                    std::string payload;
                    if (!build_entry_payload_impl(entry, payload)) {
                        handled_ids.insert(entry.id);
                        acted = true;
                        const PendingOutcome outcome =
                            make_invalid_entry_outcome(event, state_dir, "invalid queued entry");
                        if (!apply_outcome_with_retry(
                                state_dir, outcome,
                                monotonic_milliseconds() + kTickWritebackRetryMs, cancel)) {
                            result.safe_to_stop = false;
                            emit_diagnostic(state_dir, "queue-writeback",
                                            "report quarantine writeback failed; record preserved");
                        }
                        continue;
                    }
                    if (entry.next_attempt_at > now) continue;
                    due.push_back(&event);
                }
                std::stable_sort(due.begin(), due.end(),
                                 [](const EventFile *left, const EventFile *right) {
                                     if (left->entry.next_attempt_at != right->entry.next_attempt_at)
                                         return left->entry.next_attempt_at <
                                                right->entry.next_attempt_at;
                                     if (left->entry.attempts != right->entry.attempts)
                                         return left->entry.attempts < right->entry.attempts;
                                     return left->entry.id < right->entry.id;
                                 });
                for (const EventFile *event : due) {
                    if (cancel && cancel->load(std::memory_order_acquire)) {
                        result.safe_to_stop = false;
                        break;
                    }
                    handled_ids.insert(event->entry.id);
                    acted = true;
                    const QueueEntry &entry = event->entry;
                    std::string payload;
                    if (!build_entry_payload_impl(entry, payload)) {
                        const PendingOutcome outcome = make_invalid_entry_outcome(
                            *event, state_dir, "payload exceeds limits");
                        if (!apply_outcome_with_retry(
                                state_dir, outcome,
                                monotonic_milliseconds() + kTickWritebackRetryMs, cancel)) {
                            result.safe_to_stop = false;
                            emit_diagnostic(state_dir, "queue-writeback",
                                            "report quarantine writeback failed; record preserved");
                        }
                        continue;
                    }
                    const long long timeout_ms =
                        static_cast<long long>(config.timeout_seconds) * 1000LL;
                    const TransportResult transport =
                        post_payload(config, payload, timeout_ms, cancel);
                    if (transport.cancelled) {
                        result.safe_to_stop = false;
                        break;
                    }
                    const PendingOutcome outcome =
                        make_failure_outcome(*event, transport, state_dir);
                    if (!apply_outcome_with_retry(
                            state_dir, outcome,
                            monotonic_milliseconds() + kTickWritebackRetryMs, cancel)) {
                        result.safe_to_stop = false;
                        emit_diagnostic(state_dir, "queue-writeback",
                                        "report queue writeback failed; record preserved");
                    }
                }
                if (cancel && cancel->load(std::memory_order_acquire)) {
                    result.safe_to_stop = false;
                    break;
                }
                if (!acted) break;
            }
            if (timer_managed && result.safe_to_stop) {
                if (cancel && cancel->load(std::memory_order_acquire)) {
                    result.safe_to_stop = false;
                } else {
                    tick_maybe_stop_timer(state_dir, config);
                }
            }
        } else {
            ScanResult snapshot;
            if (acquire_snapshot(snapshot)) {
                if (snapshot.preserve_timer) result.safe_to_stop = false;
                const long long now = static_cast<long long>(std::time(nullptr));
                std::vector<const EventFile *> due;
                for (const auto &event : snapshot.events) {
                    const QueueEntry &entry = event.entry;
                    if (entry.endpoint != config.endpoint) continue;
                    if (!queue_entry_sendable(config.endpoint, entry.hash_version)) {
                        emit_diagnostic(state_dir, "legacy-official",
                                        "legacy untagged queue entry not sent to production endpoint; "
                                        "preserved");
                        continue;
                    }
                    std::string payload;
                    if (!build_entry_payload_impl(entry, payload)) {
                        const PendingOutcome outcome = make_invalid_entry_outcome(
                            event, state_dir, "invalid queued entry");
                        const long long write_deadline =
                            static_cast<long long>(
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    deadline - std::chrono::steady_clock::now())
                                    .count()) +
                            monotonic_milliseconds();
                        if (!apply_outcome_with_retry(state_dir, outcome, write_deadline,
                                                      cancel)) {
                            result.safe_to_stop = false;
                            emit_diagnostic(state_dir, "queue-writeback",
                                            "report quarantine writeback failed; record preserved");
                        }
                        continue;
                    }
                    if (entry.next_attempt_at > now) continue;
                    due.push_back(&event);
                }
                std::stable_sort(due.begin(), due.end(),
                                 [](const EventFile *left, const EventFile *right) {
                                     if (left->entry.next_attempt_at != right->entry.next_attempt_at)
                                         return left->entry.next_attempt_at <
                                                right->entry.next_attempt_at;
                                     if (left->entry.attempts != right->entry.attempts)
                                         return left->entry.attempts < right->entry.attempts;
                                     return left->entry.id < right->entry.id;
                                 });
                if (max_entries > 0 && due.size() > max_entries) due.resize(max_entries);
                for (const EventFile *event : due) {
                    if (cancel && cancel->load(std::memory_order_acquire)) break;
                    const long long remaining_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now())
                            .count();
                    if (remaining_ms <= 0) break;
                    const QueueEntry &entry = event->entry;
                    std::string payload;
                    if (!build_entry_payload_impl(entry, payload)) {
                        const PendingOutcome outcome = make_invalid_entry_outcome(
                            *event, state_dir, "payload exceeds limits");
                        const long long write_deadline =
                            monotonic_milliseconds() + std::max<long long>(1, remaining_ms);
                        if (!apply_outcome_with_retry(state_dir, outcome, write_deadline,
                                                      cancel)) {
                            result.safe_to_stop = false;
                            emit_diagnostic(state_dir, "queue-writeback",
                                            "report quarantine writeback failed; record preserved");
                            break;
                        }
                        continue;
                    }
                    long long timeout_ms =
                        static_cast<long long>(config.timeout_seconds) * 1000LL;
                    timeout_ms = std::min<long long>(timeout_ms, remaining_ms);
                    const TransportResult transport =
                        post_payload(config, payload, timeout_ms, cancel);
                    if (transport.cancelled) break;  // cancelled: leave this entry untouched
                    const PendingOutcome outcome =
                        make_failure_outcome(*event, transport, state_dir);
                    const long long write_deadline =
                        static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                deadline - std::chrono::steady_clock::now())
                                .count()) +
                        monotonic_milliseconds();
                    if (!apply_outcome_with_retry(state_dir, outcome, write_deadline, cancel)) {
                        result.safe_to_stop = false;
                        emit_diagnostic(state_dir, "queue-writeback",
                                        "report queue writeback failed; record preserved");
                        break;
                    }
                }
            }
        }
    } catch (...) {
        result.safe_to_stop = false;
        emit_diagnostic(state_dir, "flush-error",
                        "report flush failed; queue preserved");
    }
    release_report_lock(flush_fd);
    return result;
}

bool has_staged_candidates(const fs::path &state_dir)
{
    const fs::path staged_dir = state_dir / kLegacyStagedDirName;
    DIR *dir = nullptr;
    const DirOpenStatus open_status = open_directory_nofollow(staged_dir, dir);
    if (open_status == DirOpenStatus::Missing) return false;
    if (open_status != DirOpenStatus::Ok || !dir) return true;
    bool found = false;
    int read_error = 0;
    for (;;) {
        errno = 0;
        struct dirent *item = ::readdir(dir);
        if (!item) {
            read_error = errno;
            break;
        }
        const std::string name = item->d_name;
        if (name == "." || name == "..") continue;
        std::string id;
        if (!valid_json_record_name(name, id)) continue;
        const fs::path path = staged_dir / name;
        struct stat info {};
        if (::lstat(path.c_str(), &info) != 0) {
            if (errno != ENOENT) {
                found = true;
                break;
            }
            continue;
        }
        if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) continue;
        QueueEntry entry;
        FileIdentity identity;
        const ReadEventStatus status =
            read_event_file(path, name, id, entry, identity);
        if (status == ReadEventStatus::Ok || status == ReadEventStatus::IoError) {
            found = true;
            break;
        }
    }
    ::closedir(dir);
    return found || read_error != 0;
}

bool legacy_main_has_pending(const fs::path &state_dir)
{
    const fs::path legacy_main = state_dir / kLegacyQueueFileName;
    struct stat info {};
    if (::lstat(legacy_main.c_str(), &info) != 0) return errno != ENOENT;
    if (S_ISLNK(info.st_mode) || !S_ISREG(info.st_mode)) return true;
    std::string text;
    if (!read_limited_file(legacy_main, text, kMaxLegacyQueueBytes)) return true;
    std::vector<QueueEntry> entries;
    if (!parse_legacy_queue_text(text, entries)) {
        // Corrupt legacy queue is preserved untouched by migration; it is not
        // actionable work that should wake the timer on every refresh.
        return false;
    }
    return !entries.empty();
}

enum class PendingWake {
    None,
    Future,
    Due,
};

PendingWake pending_wake_state(const fs::path &state_dir,
                               const ReportConfig &config)
{
    if (!config.enabled) return PendingWake::None;
    ScanResult scan;
    if (!scan_queue_dir_locked(state_dir, false, scan, false))
        return PendingWake::Due;
    if (scan.io_error || scan.preserve_timer) return PendingWake::Due;
    const long long now = static_cast<long long>(std::time(nullptr));
    bool future = false;
    for (const auto &event : scan.events) {
        const QueueEntry &entry = event.entry;
        if (entry.endpoint != config.endpoint) continue;
        if (!queue_entry_matches_endpoint(entry, config.endpoint)) continue;
        std::string payload;
        if (!build_entry_payload_impl(entry, payload)) {
            return PendingWake::Due;
        }
        if (entry.next_attempt_at <= now) return PendingWake::Due;
        future = true;
    }
    if (legacy_main_has_pending(state_dir)) return PendingWake::Due;
    if (has_staged_candidates(state_dir)) return PendingWake::Due;
    return future ? PendingWake::Future : PendingWake::None;
}

bool has_matching_pending(const fs::path &state_dir, const std::string &endpoint)
{
    ReportConfig config;
    config.enabled = true;
    config.endpoint = endpoint;
    return pending_wake_state(state_dir, config) != PendingWake::None;
}

enum class TimerNotifyOutcome {
    NothingPending,
    Notified,
    Failed,
};

TimerNotifyOutcome notify_timer_for_pending(const fs::path &state_dir,
                                            const ReportConfig &config)
{
    const PendingWake wake = pending_wake_state(state_dir, config);
    if (wake == PendingWake::None) return TimerNotifyOutcome::NothingPending;
    // Newly persisted/due work (including recoverable legacy/staged queues)
    // uses restart so the timer fires promptly.  A refresh that only sees
    // future backoff deadlines uses start, which is a no-op when the timer is
    // already active and therefore never delays an existing retry schedule.
    const char *action = wake == PendingWake::Due ? "restart" : "start";
    if (run_systemctl(state_dir, config, action)) return TimerNotifyOutcome::Notified;
    return TimerNotifyOutcome::Failed;
}

struct AsyncFlushWorker {
    std::mutex mutex;
    std::condition_variable cv;
    std::set<std::string> requested_states;
    bool stop = false;
    std::atomic<bool> cancel{false};
    std::thread thread;
};

struct WorkerLocal {
    std::map<std::string, std::map<std::string, PendingOutcome>> pending;
    std::map<std::string, int> flush_locks;
    std::set<std::string> active_states;

    ~WorkerLocal()
    {
        for (const auto &item : flush_locks) release_report_lock(item.second);
    }
};

std::string state_scope_key(const fs::path &state_dir)
{
    return state_dir.lexically_normal().string();
}

void close_state_flush_lock(WorkerLocal &local, const std::string &key)
{
    const auto it = local.flush_locks.find(key);
    if (it == local.flush_locks.end()) return;
    release_report_lock(it->second);
    local.flush_locks.erase(it);
}

bool ensure_state_flush_lock(WorkerLocal &local, const std::string &key,
                             const fs::path &state_dir)
{
    if (local.flush_locks.find(key) != local.flush_locks.end()) return true;
    const LockAttempt attempt = try_acquire_report_lock(state_dir / kFlushLockName);
    if (attempt.status != LockAttemptStatus::Acquired) {
        if (attempt.status == LockAttemptStatus::Error) {
            emit_diagnostic(state_dir, "flush-lock-failed",
                            "report flush lock could not be opened; retrying");
        }
        return false;
    }
    local.flush_locks[key] = attempt.fd;
    return true;
}

long long worker_delay_for_events(const std::vector<EventFile> &events,
                                  const std::string &endpoint)
{
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const long long now_sec = now_ms >= 0 ? now_ms / 1000 : 0;
    const long long now_remainder_ms = now_ms >= 0 ? now_ms % 1000 : 0;
    bool matching = false;
    long long nearest = 0;
    for (const auto &event : events) {
        if (!queue_entry_matches_endpoint(event.entry, endpoint)) continue;
        matching = true;
        if (event.entry.next_attempt_at <= now_sec) return kWorkerMinCycleMs;
        if (nearest == 0 || event.entry.next_attempt_at < nearest)
            nearest = event.entry.next_attempt_at;
    }
    if (!matching) return -1;
    const long long max_sleep_seconds = kWorkerMaxSleepMs / 1000;
    long long delay = kWorkerMaxSleepMs;
    if (nearest - now_sec <= max_sleep_seconds + 1)
        delay = (nearest - now_sec) * 1000LL - now_remainder_ms + 1;
    if (delay < 1) delay = 1;
    if (delay > kWorkerMaxSleepMs) delay = kWorkerMaxSleepMs;
    return delay;
}

long long worker_next_delay_ms(const fs::path &state_dir, const ReportConfig &config)
{
    const LockAttempt lock = try_acquire_report_lock(state_dir / kQueueLockName);
    if (lock.status != LockAttemptStatus::Acquired) return kWorkerMinCycleMs;
    const int lock_fd = lock.fd;
    ScanResult scan;
    const bool ok = prepare_snapshot_locked(state_dir, scan);
    release_report_lock(lock_fd);
    if (!ok) return kWorkerMinCycleMs;
    return worker_delay_for_events(scan.events, config.endpoint);
}

struct StateCycleResult {
    bool keep_active = false;
    long long delay_ms = -1;
};

StateCycleResult run_worker_state(AsyncFlushWorker *worker, WorkerLocal &local,
                                  const std::string &key, const fs::path &state_dir)
{
    StateCycleResult result;
    const auto pending_it = local.pending.find(key);
    if (pending_it != local.pending.end() && !pending_it->second.empty()) {
        if (!ensure_state_flush_lock(local, key, state_dir)) {
            result.keep_active = true;
            result.delay_ms = kWorkerMinCycleMs;
            return result;
        }
        auto &pending = pending_it->second;
        for (auto it = pending.begin(); it != pending.end();) {
            if (worker->cancel.load(std::memory_order_acquire)) break;
            bool resolved = false;
            const OutcomeApplyStatus status =
                apply_single_outcome(state_dir, it->second, resolved);
            if (status == OutcomeApplyStatus::Applied) {
                it = pending.erase(it);
            } else {
                ++it;
                if (status == OutcomeApplyStatus::Busy) break;
            }
        }
        if (pending.empty()) {
            local.pending.erase(key);
            close_state_flush_lock(local, key);
        }
        if (local.pending.find(key) != local.pending.end() &&
            !local.pending[key].empty()) {
            result.keep_active = true;
            result.delay_ms = kWorkerMinCycleMs;
            return result;
        }
    }
    const ReportConfig config = load_report_config(state_dir);
    if (!config.enabled) return result;
    if (!ensure_state_flush_lock(local, key, state_dir)) {
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    ScanResult scan;
    {
        const LockAttempt queue_lock =
            try_acquire_report_lock(state_dir / kQueueLockName);
        if (queue_lock.status != LockAttemptStatus::Acquired) {
            if (queue_lock.status == LockAttemptStatus::Error) {
                emit_diagnostic(state_dir, "queue-lock-failed",
                                "report queue lock failed; retrying");
            }
            close_state_flush_lock(local, key);
            result.keep_active = true;
            result.delay_ms = kWorkerMinCycleMs;
            return result;
        }
        const int queue_fd = queue_lock.fd;
        const bool ok = prepare_snapshot_locked(state_dir, scan);
        release_report_lock(queue_fd);
        if (!ok) {
            emit_diagnostic(state_dir, "queue-unreadable",
                            "report queue unreadable or corrupt; preserved");
            close_state_flush_lock(local, key);
            result.keep_active = true;
            result.delay_ms = kWorkerMinCycleMs;
            return result;
        }
    }
    const long long now = static_cast<long long>(std::time(nullptr));
    bool matching = false;
    bool pending_failed = false;
    std::vector<const EventFile *> due;
    for (const auto &event : scan.events) {
        const QueueEntry &entry = event.entry;
        if (entry.endpoint != config.endpoint) continue;
        if (!queue_entry_matches_endpoint(entry, config.endpoint)) {
            emit_diagnostic(state_dir, "legacy-official",
                            "legacy untagged queue entry not sent to production endpoint; "
                            "preserved");
            continue;
        }
        matching = true;
        std::string payload;
        if (!build_entry_payload_impl(entry, payload)) {
            const PendingOutcome outcome =
                make_invalid_entry_outcome(event, state_dir, "invalid queued entry");
            bool resolved = false;
            const OutcomeApplyStatus status =
                apply_single_outcome(state_dir, outcome, resolved);
            if (status != OutcomeApplyStatus::Applied) {
                local.pending[key][outcome.id] = outcome;
                pending_failed = true;
            }
            continue;
        }
        if (entry.next_attempt_at > now) continue;
        due.push_back(&event);
    }
    if (pending_failed) {
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    if (due.empty()) {
        close_state_flush_lock(local, key);
        result.keep_active = matching;
        if (matching) result.delay_ms = worker_delay_for_events(scan.events, config.endpoint);
        return result;
    }
    std::stable_sort(due.begin(), due.end(),
                     [](const EventFile *left, const EventFile *right) {
                         if (left->entry.next_attempt_at != right->entry.next_attempt_at)
                             return left->entry.next_attempt_at < right->entry.next_attempt_at;
                         if (left->entry.attempts != right->entry.attempts)
                             return left->entry.attempts < right->entry.attempts;
                         return left->entry.id < right->entry.id;
                     });
    if (due.size() > kMaxEntriesPerFlush) due.resize(kMaxEntriesPerFlush);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kDefaultFlushBudgetMs);
    bool cancelled = false;
    for (const EventFile *event : due) {
        if (worker->cancel.load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }
        const long long remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count();
        if (remaining <= 0) break;
        const QueueEntry &entry = event->entry;
        std::string payload;
        if (!build_entry_payload_impl(entry, payload)) {
            const PendingOutcome outcome =
                make_invalid_entry_outcome(*event, state_dir, "payload exceeds limits");
            bool resolved = false;
            if (apply_single_outcome(state_dir, outcome, resolved) !=
                OutcomeApplyStatus::Applied) {
                local.pending[key][outcome.id] = outcome;
                pending_failed = true;
                break;
            }
            continue;
        }
        const long long request_timeout_ms =
            std::min<long long>(static_cast<long long>(config.timeout_seconds) * 1000LL,
                                remaining);
        const TransportResult transport =
            post_payload(config, payload, request_timeout_ms, &worker->cancel);
        if (transport.cancelled) {
            cancelled = true;
            break;
        }
        const PendingOutcome outcome =
            make_failure_outcome(*event, transport, state_dir);
        bool resolved = false;
        const OutcomeApplyStatus status =
            apply_single_outcome(state_dir, outcome, resolved);
        if (status != OutcomeApplyStatus::Applied) {
            local.pending[key][outcome.id] = outcome;
            pending_failed = true;
            break;
        }
    }
    if (pending_failed) {
        // Keep the flush lock during the pending write-back window so a
        // concurrent CLI/--summary sender cannot resend the stale record.
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    if (cancelled) {
        close_state_flush_lock(local, key);
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    close_state_flush_lock(local, key);
    const long long next_delay = worker_next_delay_ms(state_dir, config);
    if (next_delay < 0) return result;
    result.keep_active = true;
    result.delay_ms = next_delay;
    return result;
}

void async_flush_main(AsyncFlushWorker *worker)
{
    WorkerLocal local;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(worker->mutex);
            worker->cv.wait(lock, [worker]() {
                return worker->stop || !worker->requested_states.empty();
            });
            if (worker->stop) return;
            for (const auto &dir : worker->requested_states)
                local.active_states.insert(state_scope_key(fs::path(dir)));
            worker->requested_states.clear();
        }
        for (;;) {
            if (worker->cancel.load(std::memory_order_acquire)) return;
            if (local.active_states.empty()) break;
            long long min_delay = -1;
            for (auto it = local.active_states.begin(); it != local.active_states.end();) {
                if (worker->cancel.load(std::memory_order_acquire)) return;
                StateCycleResult cycle;
                try {
                    cycle = run_worker_state(worker, local, *it, fs::path(*it));
                } catch (...) {
                    const auto pending_it = local.pending.find(*it);
                    if (pending_it != local.pending.end() && !pending_it->second.empty()) {
                        cycle.keep_active = true;
                        cycle.delay_ms = kWorkerMinCycleMs;
                    } else {
                        close_state_flush_lock(local, *it);
                        cycle.keep_active = true;
                        cycle.delay_ms = kWorkerMinCycleMs;
                    }
                }
                if (!cycle.keep_active) {
                    it = local.active_states.erase(it);
                    continue;
                }
                ++it;
                if (cycle.delay_ms < 0) cycle.delay_ms = kWorkerMinCycleMs;
                if (min_delay < 0 || cycle.delay_ms < min_delay)
                    min_delay = cycle.delay_ms;
            }
            if (local.active_states.empty()) break;
            std::unique_lock<std::mutex> lock(worker->mutex);
            if (worker->stop) return;
            if (!worker->requested_states.empty()) {
                for (const auto &dir : worker->requested_states)
                    local.active_states.insert(state_scope_key(fs::path(dir)));
                worker->requested_states.clear();
                continue;
            }
            if (min_delay < 0) {
                worker->cv.wait(lock, [worker]() {
                    return worker->stop || !worker->requested_states.empty();
                });
            } else {
                worker->cv.wait_for(lock, std::chrono::milliseconds(min_delay),
                                    [worker]() {
                                        return worker->stop ||
                                               !worker->requested_states.empty();
                                    });
            }
            if (worker->stop) return;
            if (!worker->requested_states.empty()) {
                for (const auto &dir : worker->requested_states)
                    local.active_states.insert(state_scope_key(fs::path(dir)));
                worker->requested_states.clear();
            }
        }
    }
}

std::mutex g_async_worker_mutex;
AsyncFlushWorker *g_async_worker = nullptr;

void request_async_flush_impl(const fs::path &state_dir)
{
    try {
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return;
        if (!has_matching_pending(state_dir, config.endpoint)) return;
        std::lock_guard<std::mutex> global(g_async_worker_mutex);
        if (!g_async_worker) {
            AsyncFlushWorker *created = new AsyncFlushWorker();
            try {
                created->thread = std::thread(async_flush_main, created);
            } catch (...) {
                delete created;
                return;
            }
            g_async_worker = created;
        }
        AsyncFlushWorker *worker = g_async_worker;
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            worker->requested_states.insert(state_scope_key(state_dir));
        }
        worker->cv.notify_one();
    } catch (...) {
    }
}

RecordOutcome record_successful_install_checked(const fs::path &state_dir,
                                                const std::string &package,
                                                const std::string &app_uuid)
{
    try {
        if (!valid_debian_package_name(package)) {
            note_report_skipped(state_dir, "invalid package name");
            return RecordOutcome::Skipped;
        }
        std::string normalized_uuid;
        if (!normalize_app_uuid_impl(app_uuid, normalized_uuid)) {
            note_report_skipped(state_dir, "snapshot uuid missing or invalid");
            return RecordOutcome::Skipped;
        }
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return RecordOutcome::Skipped;
        std::string serial;
        if (!read_device_serial(serial)) {
            note_report_skipped(state_dir, "device serial missing or invalid");
            return RecordOutcome::Skipped;
        }
        const std::string device_hash = device_hash_from_serial(serial);
        std::string payload;
        if (!valid_hash(device_hash) ||
            !build_install_payload(device_hash, package, normalized_uuid, payload)) {
            note_report_skipped(state_dir, "report payload validation failed");
            return RecordOutcome::Skipped;
        }
        std::error_code dir_ec;
        fs::create_directories(state_dir, dir_ec);
        if (dir_ec && !fs::is_directory(state_dir)) {
            emit_diagnostic(state_dir, "queue-dir-failed",
                            "report state directory unavailable; event not persisted");
            return RecordOutcome::Skipped;
        }
        QueueEntry entry;
        entry.id = normalized_uuid;
        entry.uuid = normalized_uuid;
        entry.device_hash = device_hash;
        entry.package = package;
        entry.endpoint = config.endpoint;
        entry.hash_version = kDeviceHashVersion;
        const std::string key = event_key(entry);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kFirstEnqueueLockWaitMs);
        LockAttempt attempt = try_acquire_report_lock(state_dir / kQueueLockName);
        while (attempt.status == LockAttemptStatus::Busy) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const long long remaining_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                    .count();
            const long long sleep_ms =
                std::min<long long>(kFirstEnqueueLockRetryMs,
                                    std::max<long long>(1, remaining_ms));
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
            attempt = try_acquire_report_lock(state_dir / kQueueLockName);
        }
        if (attempt.status == LockAttemptStatus::Busy) {
            // Lock-conflict fallback: still publish one independent atomic
            // file.  A lock-free read-only scan preserves pending dedupe when a
            // matching record already exists without touching it.
            ScanResult scan;
            const bool scan_ok = scan_queue_dir_locked(state_dir, false, scan);
            if (scan_ok) {
                for (const auto &event : scan.events) {
                    if (event_key(event.entry) == key) return RecordOutcome::Enqueued;
                }
            }
            return publish_uuid_event_impl(state_dir, entry);
        }
        if (attempt.status != LockAttemptStatus::Acquired) {
            emit_diagnostic(state_dir, "queue-lock-failed",
                            "report queue lock failed; event not persisted");
            return RecordOutcome::Skipped;
        }
        const int lock_fd = attempt.fd;
        RecordOutcome outcome = RecordOutcome::Skipped;
        try {
            ScanResult snapshot;
            const bool snapshot_ok = prepare_snapshot_locked(state_dir, snapshot);
            if (!snapshot_ok) {
                emit_diagnostic(state_dir, "queue-unreadable",
                                "report queue unreadable or corrupt; old data preserved");
            }
            for (const auto &event : snapshot.events) {
                if (event_key(event.entry) == key) {
                    release_report_lock(lock_fd);
                    return RecordOutcome::Enqueued;
                }
            }
            const RecordOutcome published = publish_uuid_event_impl(state_dir, entry);
            outcome = published == RecordOutcome::Staged ? RecordOutcome::Enqueued
                                                         : published;
        } catch (...) {
            emit_diagnostic(state_dir, "queue-write-failed",
                            "report queue write failed; event not persisted");
            outcome = RecordOutcome::Skipped;
        }
        release_report_lock(lock_fd);
        return outcome;
    } catch (...) {
        return RecordOutcome::Skipped;
    }
}

void record_successful_install(const fs::path &state_dir, const std::string &package,
                               const std::string &app_uuid)
{
    (void)record_successful_install_checked(state_dir, package, app_uuid);
}

void note_report_skipped(const fs::path &state_dir, const std::string &reason)
{
    // Callers pass fixed reason phrases only; never include raw serials,
    // hashes or response data.
    const ReportConfig config = load_report_config(state_dir);
    if (!config.enabled) return;
    emit_diagnostic(state_dir, "skipped:" + reason, "report skipped: " + reason);
}

bool request_detached_flush(const fs::path &state_dir)
{
    try {
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return false;
        if (timer_coordination_enabled(state_dir, config)) {
            const TimerNotifyOutcome outcome =
                notify_timer_for_pending(state_dir, config);
            if (outcome == TimerNotifyOutcome::Notified) return true;
            if (outcome == TimerNotifyOutcome::NothingPending) return false;
        }
        if (!has_matching_pending(state_dir, config.endpoint)) return false;
        // The detached helper must only be spawned from a single-threaded
        // short-lived CLI process (never the multi-threaded UI); all unsafe
        // state is avoided across fork and the child performs only
        // async-signal-safe calls before exec.
        {
            std::ifstream status("/proc/self/status");
            std::string line;
            while (std::getline(status, line)) {
                if (line.rfind("Threads:", 0) == 0) {
                    const int threads = std::atoi(line.c_str() + 8);
                    if (threads > 1) {
                        emit_diagnostic(state_dir, "detached-multithread",
                                        "detached report helper not spawned from a "
                                        "multi-threaded process");
                        return false;
                    }
                    break;
                }
            }
        }
        const char *executable = "/proc/self/exe";
        if (::access(executable, X_OK) != 0) {
            emit_diagnostic(state_dir, "detached-spawn",
                            "detached report helper executable unavailable");
            return false;
        }
        const std::string state_argument = state_dir.lexically_normal().string();
        char *const argv[] = {
            const_cast<char *>(executable),
            const_cast<char *>("--flush-install-reports"),
            const_cast<char *>(state_argument.c_str()),
            nullptr,
        };
        const pid_t child = ::fork();
        if (child < 0) {
            emit_diagnostic(state_dir, "detached-spawn",
                            "detached report helper spawn failed");
            return false;
        }
        if (child == 0) {
            ::setsid();
            const pid_t grandchild = ::fork();
            if (grandchild < 0) ::_exit(1);
            if (grandchild > 0) ::_exit(0);
            const int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            for (int fd = 3; fd < 1024; ++fd) ::close(fd);
            ::execv(executable, argv);
            ::_exit(127);
        }
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            emit_diagnostic(state_dir, "detached-spawn",
                            "detached report helper spawn failed");
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void flush_pending_reports(const fs::path &state_dir)
{
    try {
        if (state_dir.empty()) return;
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return;
        if (timer_coordination_enabled(state_dir, config)) {
            const TimerNotifyOutcome outcome =
                notify_timer_for_pending(state_dir, config);
            if (outcome != TimerNotifyOutcome::Failed) return;
        }
        flush_pass(state_dir, nullptr, kDefaultFlushBudgetMs, kMaxEntriesPerFlush,
                   false, config, false);
    } catch (...) {
    }
}

void request_async_flush(const fs::path &state_dir)
{
    try {
        if (state_dir.empty()) return;
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return;
        if (timer_coordination_enabled(state_dir, config)) {
            const TimerNotifyOutcome outcome =
                notify_timer_for_pending(state_dir, config);
            if (outcome != TimerNotifyOutcome::Failed) return;
        }
        request_async_flush_impl(state_dir);
    } catch (...) {
    }
}

void shutdown_async_flush()
{
    try {
        std::lock_guard<std::mutex> global(g_async_worker_mutex);
        AsyncFlushWorker *worker = g_async_worker;
        g_async_worker = nullptr;
        if (!worker) return;
        worker->cancel.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            worker->stop = true;
        }
        worker->cv.notify_all();
        if (worker->thread.joinable()) worker->thread.join();
        delete worker;
    } catch (...) {
    }
}

int run_install_report_tick(const fs::path &state_dir, bool allow_stop)
{
    try {
        if (state_dir.empty()) return 0;
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return 0;
        const bool timer_managed = timer_coordination_enabled(state_dir, config);
        flush_pass(state_dir, nullptr, 0, 0, true, config,
                   timer_managed && allow_stop);
    } catch (...) {
        emit_diagnostic(state_dir, "tick-error", "install report tick failed");
    }
    return 0;
}

void start_install_report_timer(const fs::path &state_dir)
{
    try {
        if (state_dir.empty()) return;
        const ReportConfig config = load_report_config(state_dir);
        if (!config.enabled) return;
        if (!timer_coordination_enabled(state_dir, config)) return;
        (void)run_systemctl(state_dir, config, "start");
    } catch (...) {
    }
}

}  // namespace install_report
}  // namespace appstore
