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
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <openssl/evp.h>

#ifdef APPSTORE_USE_LIBCURL
#include <curl/curl.h>
#endif

namespace appstore {
namespace install_report {

namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char *kInstallReportUrlEnv = "M5APPSTORE_INSTALL_REPORT_URL";
constexpr const char *kInstallReportCaEnv = "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE";
constexpr const char *kInstallReportTimeoutEnv = "M5APPSTORE_INSTALL_REPORT_TIMEOUT";
constexpr const char *kInstallReportSerialFileEnv = "M5APPSTORE_INSTALL_REPORT_SERIAL_FILE";
constexpr const char *kInstallReportBackoffBaseEnv =
    "M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS";
constexpr const char *kInstallReportBackoffMaxEnv =
    "M5APPSTORE_INSTALL_REPORT_BACKOFF_MAX_SECONDS";
constexpr const char *kInstallationsPath = "/v1/installations";
constexpr const char *kQueueFileName = "install-reports.json";
constexpr const char *kQueueLockName = "install-reports.lock";
constexpr const char *kFlushLockName = "install-reports.flush.lock";
constexpr const char *kStagedQueueDirName = "install-reports.staged";
constexpr size_t kMaxPayloadBytes = 1024;
constexpr size_t kMaxEntriesPerFlush = 4;
constexpr size_t kMaxSerialFileBytes = 4096;
constexpr size_t kMaxCpuinfoBytes = 256 * 1024;
constexpr int kDefaultTimeoutSeconds = 5;
constexpr int kMaximumTimeoutSeconds = 30;
constexpr int kDefaultBackoffBaseSeconds = 30;
constexpr int kMaximumBackoffBaseSeconds = 86400;
constexpr int kDefaultBackoffMaxSeconds = 3600;
constexpr int kMaximumBackoffMaxSeconds = 604800;
constexpr long long kDefaultFlushBudgetMs = 6000;
constexpr long long kWritebackLockRetryMs = 25;
constexpr long long kFirstEnqueueLockWaitMs = 200;
constexpr long long kFirstEnqueueLockRetryMs = 5;
constexpr long long kWorkerMinCycleMs = 250;
constexpr long long kWorkerMaxSleepMs = 3600000;
#ifdef APPSTORE_USE_LIBCURL
constexpr long kCancelPollMs = 20;
#endif

struct ReportConfig {
    bool enabled = false;
    std::string endpoint;
    std::string ca_bundle;
    int timeout_seconds = kDefaultTimeoutSeconds;
    int backoff_base_seconds = kDefaultBackoffBaseSeconds;
    int backoff_max_seconds = kDefaultBackoffMaxSeconds;
};

struct QueueEntry {
    std::string id;
    std::string device_hash;
    std::string package;
    std::string endpoint;
    int attempts = 0;
    long long next_attempt_at = 0;
};

struct PendingOutcome {
    std::string id;
    std::string endpoint;
    std::string device_hash;
    std::string package;
    DeliveryOutcome outcome = DeliveryOutcome::Retry;
    int base_attempts = 0;
    int attempts_after = 0;
    long long next_attempt_at = 0;
};

int parse_bounded_env(const char *name, int fallback, int minimum, int maximum)
{
    const char *value = std::getenv(name);
    if (!value || !value[0]) return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (!end || *end != '\0' || parsed < minimum || parsed > maximum) return fallback;
    return static_cast<int>(parsed);
}

ReportConfig load_report_config()
{
    ReportConfig config;
    const char *raw_url = std::getenv(kInstallReportUrlEnv);
    if (!raw_url || !raw_url[0]) return config;
    if (!normalize_report_url(raw_url, config.endpoint)) return config;
    config.enabled = true;
    if (const char *ca = std::getenv(kInstallReportCaEnv); ca && ca[0])
        config.ca_bundle = ca;
    config.timeout_seconds =
        parse_bounded_env(kInstallReportTimeoutEnv, kDefaultTimeoutSeconds, 1,
                          kMaximumTimeoutSeconds);
    config.backoff_base_seconds =
        parse_bounded_env(kInstallReportBackoffBaseEnv, kDefaultBackoffBaseSeconds, 0,
                          kMaximumBackoffBaseSeconds);
    config.backoff_max_seconds =
        parse_bounded_env(kInstallReportBackoffMaxEnv, kDefaultBackoffMaxSeconds, 0,
                          kMaximumBackoffMaxSeconds);
    if (config.backoff_max_seconds > 0 &&
        config.backoff_max_seconds < config.backoff_base_seconds)
        config.backoff_max_seconds = config.backoff_base_seconds;
    return config;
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

LockAttempt try_acquire_lock_file(const fs::path &path)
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

void release_lock_file(int fd)
{
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    ::close(fd);
}

struct QueueLoadResult {
    enum class Status {
        Missing,
        Ok,
        Error,
    };
    Status status = Status::Error;
    std::vector<QueueEntry> entries;
};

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
    return true;
}

QueueLoadResult load_queue_entries(const fs::path &path)
{
    QueueLoadResult result;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        result.status =
            errno == ENOENT ? QueueLoadResult::Status::Missing : QueueLoadResult::Status::Error;
        return result;
    }
    std::string text;
    char buffer[4096];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            result.status = QueueLoadResult::Status::Error;
            return result;
        }
        if (count == 0) break;
        text.append(buffer, static_cast<size_t>(count));
    }
    ::close(fd);
    try {
        const json root = json::parse(text);
        if (!root.is_object() || !root.contains("entries") || !root["entries"].is_array()) {
            result.status = QueueLoadResult::Status::Error;
            return result;
        }
        for (const auto &item : root["entries"]) {
            QueueEntry entry;
            if (!parse_queue_item(item, entry)) {
                result.status = QueueLoadResult::Status::Error;
                result.entries.clear();
                return result;
            }
            result.entries.push_back(std::move(entry));
        }
        result.status = QueueLoadResult::Status::Ok;
    } catch (...) {
        result.status = QueueLoadResult::Status::Error;
        result.entries.clear();
    }
    return result;
}

bool merge_staged_into_queue(const fs::path &state_dir, QueueLoadResult &queue);

QueueLoadResult load_queue_locked(const fs::path &state_dir, bool merge_staged)
{
    QueueLoadResult result;
    const LockAttempt attempt =
        try_acquire_lock_file(state_dir / kQueueLockName);
    if (attempt.status != LockAttemptStatus::Acquired) return result;
    try {
        result = load_queue_entries(state_dir / kQueueFileName);
        if (merge_staged &&
            result.status != QueueLoadResult::Status::Error &&
            !merge_staged_into_queue(state_dir, result)) {
            result = QueueLoadResult();
            result.status = QueueLoadResult::Status::Error;
        }
    } catch (...) {
        result = QueueLoadResult();
        result.status = QueueLoadResult::Status::Error;
    }
    release_lock_file(attempt.fd);
    return result;
}

void write_queue_atomic(const fs::path &path, const json &value)
{
    fs::create_directories(path.parent_path());
    static std::atomic<unsigned long long> temporary_counter{0};
    const std::string text = value.dump(2) + "\n";
    fs::path temporary;
    int fd = -1;
    for (int attempt = 0; attempt < 32 && fd < 0; ++attempt) {
        std::ostringstream name;
        name << path.filename().string() << ".tmp." << static_cast<long>(::getpid()) << '.'
             << temporary_counter.fetch_add(1, std::memory_order_relaxed);
        temporary = path.parent_path() / name.str();
        fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno != EEXIST) break;
    }
    if (fd < 0) throw std::runtime_error("unable to create install report queue");
    try {
        size_t offset = 0;
        while (offset < text.size()) {
            const ssize_t written =
                ::write(fd, text.data() + offset, text.size() - offset);
            if (written < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error("unable to write install report queue");
            }
            if (written == 0)
                throw std::runtime_error("unable to write install report queue");
            offset += static_cast<size_t>(written);
        }
        if (::fsync(fd) != 0)
            throw std::runtime_error("unable to sync install report queue");
        if (::close(fd) != 0) {
            fd = -1;
            throw std::runtime_error("unable to close install report queue");
        }
        fd = -1;
        fs::rename(temporary, path);
        const int directory_fd =
            ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd >= 0) {
            ::fsync(directory_fd);
            ::close(directory_fd);
        }
    } catch (...) {
        if (fd >= 0) ::close(fd);
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

json queue_json(const std::vector<QueueEntry> &entries)
{
    json list = json::array();
    for (const auto &entry : entries) {
        list.push_back({{"id", entry.id},
                        {"device_hash", entry.device_hash},
                        {"package", entry.package},
                        {"endpoint", entry.endpoint},
                        {"attempts", entry.attempts},
                        {"next_attempt_at", entry.next_attempt_at}});
    }
    return {{"schema_version", 1}, {"entries", std::move(list)}};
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

bool valid_event_id(const std::string &id)
{
    if (id.empty() || id.size() > 128) return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char ch) {
        return std::isalnum(ch) != 0 || ch == '-' || ch == '_';
    });
}

std::string staged_file_name(const std::string &id)
{
    return id + ".json";
}

bool staged_event_id_from_filename(const std::string &name, std::string &id)
{
    constexpr size_t kSuffixLength = 5;
    if (name.size() <= kSuffixLength ||
        name.compare(name.size() - kSuffixLength, kSuffixLength, ".json") != 0)
        return false;
    const std::string candidate = name.substr(0, name.size() - kSuffixLength);
    if (!valid_event_id(candidate)) return false;
    id = candidate;
    return true;
}

bool has_staged_candidates(const fs::path &state_dir)
{
    const fs::path staged_dir = state_dir / kStagedQueueDirName;
    std::error_code ec;
    if (!fs::exists(staged_dir, ec)) return ec ? true : false;
    if (!fs::is_directory(staged_dir, ec)) return ec ? true : false;
    fs::directory_iterator it(staged_dir, ec);
    if (ec) return true;
    for (const auto &entry : it) {
        std::error_code file_ec;
        if (!entry.is_regular_file(file_ec)) continue;
        std::string id;
        if (staged_event_id_from_filename(entry.path().filename().string(), id))
            return true;
    }
    return false;
}

// Merges atomically published staged events into the latest queue while the
// caller holds the queue lock. Valid staged files are removed only after the
// updated queue has been written (or the event was already present). Merge or
// cleanup failures are reported as false so callers do not send from a queue
// whose staged fallback is inconsistent.
bool merge_staged_into_queue(const fs::path &state_dir, QueueLoadResult &queue)
{
    const fs::path staged_dir = state_dir / kStagedQueueDirName;
    std::error_code ec;
    if (!fs::exists(staged_dir, ec)) return !ec;
    if (ec) return false;
    if (!fs::is_directory(staged_dir, ec)) return !ec;
    if (ec) return false;
    std::vector<std::pair<fs::path, QueueEntry>> staged;
    for (fs::directory_iterator it(staged_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const fs::path path = it->path();
        std::error_code file_ec;
        if (!it->is_regular_file(file_ec)) {
            if (file_ec) return false;
            continue;
        }
        std::string event_id;
        if (!staged_event_id_from_filename(path.filename().string(), event_id)) continue;
        const QueueLoadResult loaded = load_queue_entries(path);
        if (loaded.status != QueueLoadResult::Status::Ok ||
            loaded.entries.size() != 1)
            continue;
        const QueueEntry &entry = loaded.entries[0];
        if (entry.id != event_id || !valid_hash(entry.device_hash) ||
            !valid_debian_package_name(entry.package) || entry.endpoint.empty() ||
            entry.endpoint.size() > 1024)
            continue;
        staged.emplace_back(path, entry);
    }
    if (ec) return false;
    if (staged.empty()) return true;
    std::sort(staged.begin(), staged.end(),
              [](const auto &left, const auto &right) {
                  return left.first.filename().string() <
                         right.first.filename().string();
              });
    bool added = false;
    std::vector<fs::path> removable;
    removable.reserve(staged.size());
    for (const auto &item : staged) {
        const QueueEntry &entry = item.second;
        bool present = false;
        for (const auto &existing : queue.entries) {
            if (existing.device_hash == entry.device_hash &&
                existing.package == entry.package &&
                existing.endpoint == entry.endpoint) {
                present = true;
                break;
            }
        }
        if (!present) {
            queue.entries.push_back(entry);
            if (queue.status == QueueLoadResult::Status::Missing)
                queue.status = QueueLoadResult::Status::Ok;
            added = true;
        }
        removable.push_back(item.first);
    }
    if (added) {
        try {
            write_queue_atomic(state_dir / kQueueFileName, queue_json(queue.entries));
        } catch (...) {
            return false;
        }
    }
    bool cleanup_ok = true;
    for (const auto &path : removable) {
        std::error_code remove_ec;
        if (!fs::remove(path, remove_ec) &&
            remove_ec != std::errc::no_such_file_or_directory) {
            cleanup_ok = false;
        }
    }
    return cleanup_ok;
}

long long next_attempt_after_failure(int attempts, const ReportConfig &config, long long now)
{
    if (attempts <= 0 || config.backoff_base_seconds <= 0) return 0;
    long long delay = config.backoff_base_seconds;
    for (int step = 1; step < attempts; ++step) {
        if (config.backoff_max_seconds > 0 && delay >= config.backoff_max_seconds) {
            delay = config.backoff_max_seconds;
            break;
        }
        delay *= 2;
        if (delay > 86400LL * 365) break;
    }
    if (config.backoff_max_seconds > 0 && delay > config.backoff_max_seconds)
        delay = config.backoff_max_seconds;
    return delay <= 0 ? 0 : now + delay;
}

long long current_epoch_seconds_ceiling()
{
    const auto now = std::chrono::system_clock::now();
    const auto whole = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const long long seconds = whole.time_since_epoch().count();
    return now > whole ? seconds + 1 : seconds;
}

#ifdef APPSTORE_USE_LIBCURL
size_t response_write_callback(char *data, size_t size, size_t nmemb, void *userdata)
{
    (void)data;
    (void)userdata;
    if (nmemb != 0 && size > static_cast<size_t>(-1) / nmemb) return 0;
    // The response body is not needed and is never stored or logged; consume and
    // discard every byte without a size cap so status classification is
    // independent of the response body.
    return size * nmemb;
}

bool ensure_curl_global_init()
{
    static const bool ready =
        curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    return ready;
}

// Returns true when a definitive delivery outcome was obtained, or false when
// cancellation aborted the request before it completed.
bool post_payload(const ReportConfig &config, const std::string &payload,
                  long long timeout_ms, const std::atomic<bool> *cancel,
                  DeliveryOutcome &outcome)
{
    outcome = DeliveryOutcome::Retry;
    if (!ensure_curl_global_init()) return true;
    CURL *curl = curl_easy_init();
    if (!curl) return true;
    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Expect:");
    const long bounded_ms = static_cast<long>(std::max<long long>(1, timeout_ms));
    const long connect_ms = std::min(3000L, bounded_ms);
    curl_easy_setopt(curl, CURLOPT_URL, config.endpoint.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, bounded_ms);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CardputerZero-AppStore/0.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &response_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);
    if (!config.ca_bundle.empty())
        curl_easy_setopt(curl, CURLOPT_CAINFO, config.ca_bundle.c_str());
    CURLM *multi = curl_multi_init();
    if (!multi) {
        if (headers) curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return true;
    }
    if (curl_multi_add_handle(multi, curl) != CURLM_OK) {
        if (headers) curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        curl_multi_cleanup(multi);
        return true;
    }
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
        curl_multi_poll(multi, nullptr, 0, poll_ms, nullptr);
    }
    long status = 0;
    if (completed && result == CURLE_OK)
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_multi_remove_handle(multi, curl);
    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    curl_multi_cleanup(multi);
    if (cancelled) return false;
    if (result != CURLE_OK) {
        outcome = DeliveryOutcome::Retry;
        return true;
    }
    outcome = classify_http_status(status);
    return true;
}
#else
bool post_payload(const ReportConfig &, const std::string &, long long,
                  const std::atomic<bool> *, DeliveryOutcome &outcome)
{
    outcome = DeliveryOutcome::Retry;
    return true;
}
#endif

enum class QueueApplyResult {
    Applied,
    Busy,
    Error,
};

// Applies uncommitted delivery outcomes to the latest queue under the queue
// lock, merging by id and preserving concurrent additions and replaced records.
// Busy means the non-blocking lock attempt lost to a concurrent holder and the
// caller may retry the local write-back later; Error means the queue could not
// safely be read or atomically rewritten and callers must keep the outcomes.
QueueApplyResult apply_outcomes_to_queue_checked(
    const fs::path &state_dir, const std::map<std::string, PendingOutcome> &outcomes,
    std::vector<std::string> &resolved_ids)
{
    resolved_ids.clear();
    if (outcomes.empty()) return QueueApplyResult::Applied;
    const LockAttempt attempt =
        try_acquire_lock_file(state_dir / kQueueLockName);
    if (attempt.status == LockAttemptStatus::Busy) return QueueApplyResult::Busy;
    if (attempt.status != LockAttemptStatus::Acquired)
        return QueueApplyResult::Error;
    const int lock_fd = attempt.fd;
    bool committed = false;
    try {
        const QueueLoadResult loaded = load_queue_entries(state_dir / kQueueFileName);
        if (loaded.status == QueueLoadResult::Status::Error) {
            release_lock_file(lock_fd);
            return QueueApplyResult::Error;
        }
        if (loaded.status == QueueLoadResult::Status::Missing) {
            for (const auto &item : outcomes) resolved_ids.push_back(item.first);
            release_lock_file(lock_fd);
            return QueueApplyResult::Applied;
        }
        std::vector<QueueEntry> remaining;
        remaining.reserve(loaded.entries.size());
        std::vector<std::string> resolved;
        bool changed = false;
        for (auto entry : loaded.entries) {
            const auto outcome = outcomes.find(entry.id);
            if (outcome == outcomes.end()) {
                remaining.push_back(std::move(entry));
                continue;
            }
            const PendingOutcome &record = outcome->second;
            if (record.endpoint != entry.endpoint ||
                record.device_hash != entry.device_hash ||
                record.package != entry.package) {
                // The record was concurrently replaced by a different target.
                remaining.push_back(std::move(entry));
                continue;
            }
            if (record.outcome == DeliveryOutcome::Delivered ||
                record.outcome == DeliveryOutcome::Permanent) {
                resolved.push_back(entry.id);
                changed = true;
                continue;
            }
            if (entry.attempts == record.base_attempts) {
                entry.attempts = record.attempts_after;
                entry.next_attempt_at = record.next_attempt_at;
                changed = true;
            }
            // When attempts already advanced, another writer persisted an
            // outcome for this id; keep the newer record instead of doubling it.
            resolved.push_back(entry.id);
            remaining.push_back(std::move(entry));
        }
        for (const auto &item : outcomes) {
            if (std::find(resolved.begin(), resolved.end(), item.first) == resolved.end())
                resolved.push_back(item.first);
        }
        if (changed) write_queue_atomic(state_dir / kQueueFileName, queue_json(remaining));
        resolved_ids = std::move(resolved);
        committed = true;
    } catch (...) {
        committed = false;
    }
    release_lock_file(lock_fd);
    return committed ? QueueApplyResult::Applied : QueueApplyResult::Error;
}

bool apply_outcomes_to_queue(const fs::path &state_dir,
                             const std::map<std::string, PendingOutcome> &outcomes,
                             std::vector<std::string> &resolved_ids)
{
    return apply_outcomes_to_queue_checked(state_dir, outcomes, resolved_ids) ==
           QueueApplyResult::Applied;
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
        for (const auto &item : flush_locks) release_lock_file(item.second);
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
    release_lock_file(it->second);
    local.flush_locks.erase(it);
}

bool ensure_state_flush_lock(WorkerLocal &local, const std::string &key, const fs::path &state_dir)
{
    if (local.flush_locks.find(key) != local.flush_locks.end()) return true;
    const LockAttempt attempt = try_acquire_lock_file(state_dir / kFlushLockName);
    if (attempt.status != LockAttemptStatus::Acquired) return false;
    local.flush_locks[key] = attempt.fd;
    return true;
}

long long worker_delay_for_entries(const std::vector<QueueEntry> &entries,
                                   const std::string &endpoint)
{
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const long long now_sec = now_ms >= 0 ? now_ms / 1000 : 0;
    const long long now_remainder_ms = now_ms >= 0 ? now_ms % 1000 : 0;
    bool matching = false;
    long long nearest = 0;
    for (const auto &entry : entries) {
        if (entry.endpoint != endpoint) continue;
        matching = true;
        if (entry.next_attempt_at <= now_sec) return kWorkerMinCycleMs;
        if (nearest == 0 || entry.next_attempt_at < nearest)
            nearest = entry.next_attempt_at;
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
    const QueueLoadResult loaded = load_queue_locked(state_dir, true);
    if (loaded.status == QueueLoadResult::Status::Error) return kWorkerMinCycleMs;
    if (loaded.status == QueueLoadResult::Status::Missing) return -1;
    return worker_delay_for_entries(loaded.entries, config.endpoint);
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
        std::vector<std::string> resolved;
        if (apply_outcomes_to_queue(state_dir, pending_it->second, resolved)) {
            for (const auto &id : resolved) pending_it->second.erase(id);
            if (pending_it->second.empty()) {
                local.pending.erase(key);
                close_state_flush_lock(local, key);
            }
        }
        if (local.pending.find(key) != local.pending.end() &&
            !local.pending[key].empty()) {
            result.keep_active = true;
            result.delay_ms = kWorkerMinCycleMs;
            return result;
        }
    }
    const ReportConfig config = load_report_config();
    if (!config.enabled) return result;
    if (!ensure_state_flush_lock(local, key, state_dir)) {
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    const QueueLoadResult loaded = load_queue_locked(state_dir, true);
    if (loaded.status == QueueLoadResult::Status::Error) {
        close_state_flush_lock(local, key);
        result.keep_active = true;
        result.delay_ms = kWorkerMinCycleMs;
        return result;
    }
    const std::vector<QueueEntry> &entries = loaded.entries;
    const long long now = static_cast<long long>(std::time(nullptr));
    bool matching = false;
    std::vector<const QueueEntry *> due;
    std::map<std::string, PendingOutcome> outcomes;
    for (const auto &entry : entries) {
        if (entry.endpoint != config.endpoint) continue;
        matching = true;
        if (!valid_hash(entry.device_hash) || !valid_debian_package_name(entry.package)) {
            PendingOutcome record;
            record.id = entry.id;
            record.endpoint = entry.endpoint;
            record.device_hash = entry.device_hash;
            record.package = entry.package;
            record.outcome = DeliveryOutcome::Permanent;
            record.base_attempts = entry.attempts;
            record.attempts_after = entry.attempts;
            outcomes[entry.id] = std::move(record);
            continue;
        }
        if (entry.next_attempt_at > now) continue;
        due.push_back(&entry);
    }
    if (due.empty() && outcomes.empty()) {
        close_state_flush_lock(local, key);
        result.keep_active = matching;
        if (matching) result.delay_ms = worker_delay_for_entries(entries, config.endpoint);
        return result;
    }
    std::stable_sort(due.begin(), due.end(),
                     [](const QueueEntry *left, const QueueEntry *right) {
                         if (left->next_attempt_at != right->next_attempt_at)
                             return left->next_attempt_at < right->next_attempt_at;
                         if (left->attempts != right->attempts)
                             return left->attempts < right->attempts;
                         return left->id < right->id;
                     });
    if (due.size() > kMaxEntriesPerFlush) due.resize(kMaxEntriesPerFlush);
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kDefaultFlushBudgetMs);
    bool cancelled = false;
    for (const QueueEntry *entry : due) {
        if (worker->cancel.load(std::memory_order_acquire)) {
            cancelled = true;
            break;
        }
        const long long remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count();
        if (remaining <= 0) break;
        std::string payload;
        if (!build_install_payload(entry->device_hash, entry->package, payload)) {
            PendingOutcome record;
            record.id = entry->id;
            record.endpoint = entry->endpoint;
            record.device_hash = entry->device_hash;
            record.package = entry->package;
            record.outcome = DeliveryOutcome::Permanent;
            record.base_attempts = entry->attempts;
            record.attempts_after = entry->attempts;
            outcomes[entry->id] = std::move(record);
            continue;
        }
        const long long request_timeout_ms =
            std::min<long long>(static_cast<long long>(config.timeout_seconds) * 1000LL,
                                remaining);
        DeliveryOutcome outcome = DeliveryOutcome::Retry;
        if (!post_payload(config, payload, request_timeout_ms, &worker->cancel, outcome)) {
            cancelled = true;
            break;
        }
        PendingOutcome record;
        record.id = entry->id;
        record.endpoint = entry->endpoint;
        record.device_hash = entry->device_hash;
        record.package = entry->package;
        record.outcome = outcome;
        record.base_attempts = entry->attempts;
        if (outcome == DeliveryOutcome::Retry) {
            record.attempts_after = std::min(entry->attempts + 1, 1000000);
            // Compute the deadline from the failure instant, rounding up to
            // whole Unix seconds so a positive backoff waits at least its full
            // configured delay; backoff=0 still yields next_attempt_at=0.
            record.next_attempt_at = next_attempt_after_failure(
                record.attempts_after, config, current_epoch_seconds_ceiling());
        } else {
            record.attempts_after = entry->attempts;
        }
        outcomes[entry->id] = std::move(record);
    }
    if (!outcomes.empty()) {
        auto &pending_map = local.pending[key];
        for (auto &item : outcomes) pending_map[item.first] = std::move(item.second);
        std::vector<std::string> resolved;
        if (apply_outcomes_to_queue(state_dir, pending_map, resolved)) {
            for (const auto &id : resolved) pending_map.erase(id);
            if (pending_map.empty()) {
                local.pending.erase(key);
                close_state_flush_lock(local, key);
            }
        }
    }
    const auto pending_after = local.pending.find(key);
    if (pending_after != local.pending.end() && !pending_after->second.empty()) {
        // Keep the flush lock for the whole pending write-back window so a
        // concurrent CLI/--summary sender cannot resend the stale queue entry.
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

bool has_matching_pending(const fs::path &state_dir, const std::string &endpoint)
{
    const QueueLoadResult loaded = load_queue_locked(state_dir, false);
    if (loaded.status == QueueLoadResult::Status::Error) return true;
    if (loaded.status == QueueLoadResult::Status::Ok) {
        for (const auto &entry : loaded.entries) {
            if (entry.endpoint == endpoint) return true;
        }
    }
    return has_staged_candidates(state_dir);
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
    const std::string authority = slash == std::string::npos ? remainder : remainder.substr(0, slash);
    const std::string path = slash == std::string::npos ? "" : remainder.substr(slash);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    for (unsigned char ch : authority) {
        const bool allowed = std::isalnum(ch) || ch == '.' || ch == '-' || ch == ':' ||
                             ch == '[' || ch == ']';
        if (!allowed) return false;
    }
    if (authority.front() == ':' || authority.back() == ':') return false;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        const std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5 ||
            !std::all_of(port.begin(), port.end(), [](unsigned char ch) { return std::isdigit(ch); }))
            return false;
        const long value = std::strtol(port.c_str(), nullptr, 10);
        if (value < 1 || value > 65535) return false;
    }
    if (path.empty() || path == "/")
        endpoint = "https://" + authority + kInstallationsPath;
    else if (path == kInstallationsPath)
        endpoint = "https://" + authority + kInstallationsPath;
    else
        return false;
    return endpoint.size() <= 1024;
}

bool parse_serial_text(const std::string &raw, std::string &normalized)
{
    normalized.clear();
    size_t begin = 0;
    size_t end = raw.size();
    auto trim_char = [](unsigned char ch) { return ch == '\0' || std::isspace(ch) != 0; };
    while (begin < end && trim_char(static_cast<unsigned char>(raw[begin]))) ++begin;
    while (end > begin && trim_char(static_cast<unsigned char>(raw[end - 1]))) --end;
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

bool build_install_payload(const std::string &device_hash, const std::string &package,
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

DeliveryOutcome classify_http_status(long status)
{
    if (status >= 200 && status < 300) return DeliveryOutcome::Delivered;
    if (status <= 0) return DeliveryOutcome::Retry;
    if (status == 408 || status == 429 || status >= 500) return DeliveryOutcome::Retry;
    // Remaining 4xx responses and redirects (never followed) are treated as
    // permanent invalid requests under the tentative client rules.
    return DeliveryOutcome::Permanent;
}

void record_successful_install(const fs::path &state_dir, const std::string &package)
{
    try {
        if (!valid_debian_package_name(package)) return;
        const ReportConfig config = load_report_config();
        if (!config.enabled) return;
        std::string serial;
        if (!read_device_serial(serial)) return;
        const std::string device_hash = sha256_hex(serial);
        std::string payload;
        if (!valid_hash(device_hash) || !build_install_payload(device_hash, package, payload)) return;
        fs::create_directories(state_dir);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kFirstEnqueueLockWaitMs);
        LockAttempt attempt = try_acquire_lock_file(state_dir / kQueueLockName);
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
            attempt = try_acquire_lock_file(state_dir / kQueueLockName);
        }
        if (attempt.status == LockAttemptStatus::Busy) {
            const QueueEntry entry{make_event_id(), device_hash, package,
                                   config.endpoint, 0, 0};
            write_queue_atomic(
                state_dir / kStagedQueueDirName / staged_file_name(entry.id),
                queue_json(std::vector<QueueEntry>{entry}));
            return;
        }
        if (attempt.status != LockAttemptStatus::Acquired) return;
        const int lock_fd = attempt.fd;
        try {
            const QueueLoadResult loaded = load_queue_entries(state_dir / kQueueFileName);
            if (loaded.status == QueueLoadResult::Status::Error) {
                release_lock_file(lock_fd);
                return;
            }
            std::vector<QueueEntry> entries;
            if (loaded.status == QueueLoadResult::Status::Ok) entries = loaded.entries;
            bool merged = false;
            for (const auto &entry : entries) {
                if (entry.device_hash == device_hash && entry.package == package &&
                    entry.endpoint == config.endpoint) {
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                entries.push_back({make_event_id(), device_hash, package, config.endpoint, 0, 0});
                write_queue_atomic(state_dir / kQueueFileName, queue_json(entries));
            }
        } catch (...) {
        }
        release_lock_file(lock_fd);
    } catch (...) {
    }
}

namespace {

void flush_pass(const fs::path &state_dir, const std::atomic<bool> *cancel,
                long long budget_ms)
{
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max<long long>(0, budget_ms));
    try {
        const ReportConfig config = load_report_config();
        if (!config.enabled) return;
        fs::create_directories(state_dir);
        const LockAttempt flush_attempt =
            try_acquire_lock_file(state_dir / kFlushLockName);
        if (flush_attempt.status != LockAttemptStatus::Acquired) return;
        const int flush_fd = flush_attempt.fd;
        try {
            const long long now = static_cast<long long>(std::time(nullptr));
            // Always attempt the snapshot lock non-blockingly; when it is busy
            // a short-lived CLI flush yields immediately instead of waiting.
            const QueueLoadResult loaded = load_queue_locked(state_dir, true);
            if (loaded.status == QueueLoadResult::Status::Error) {
                release_lock_file(flush_fd);
                return;
            }
            const std::vector<QueueEntry> &snapshot = loaded.entries;
            std::map<std::string, PendingOutcome> outcomes;
            std::vector<const QueueEntry *> due;
            for (const auto &entry : snapshot) {
                if (entry.endpoint != config.endpoint) continue;
                if (!valid_hash(entry.device_hash) ||
                    !valid_debian_package_name(entry.package)) {
                    PendingOutcome record;
                    record.id = entry.id;
                    record.endpoint = entry.endpoint;
                    record.device_hash = entry.device_hash;
                    record.package = entry.package;
                    record.outcome = DeliveryOutcome::Permanent;
                    record.base_attempts = entry.attempts;
                    record.attempts_after = entry.attempts;
                    outcomes[entry.id] = std::move(record);
                    continue;
                }
                if (entry.next_attempt_at > now) continue;
                due.push_back(&entry);
            }
            std::stable_sort(due.begin(), due.end(),
                             [](const QueueEntry *left, const QueueEntry *right) {
                                 if (left->next_attempt_at != right->next_attempt_at)
                                     return left->next_attempt_at < right->next_attempt_at;
                                 if (left->attempts != right->attempts)
                                     return left->attempts < right->attempts;
                                 return left->id < right->id;
                             });
            if (due.size() > kMaxEntriesPerFlush) due.resize(kMaxEntriesPerFlush);
            for (const QueueEntry *entry : due) {
                if (cancel && cancel->load(std::memory_order_acquire)) break;
                const long long remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - std::chrono::steady_clock::now())
                        .count();
                if (remaining <= 0) break;
                std::string payload;
                if (!build_install_payload(entry->device_hash, entry->package, payload)) {
                    PendingOutcome record;
                    record.id = entry->id;
                    record.endpoint = entry->endpoint;
                    record.device_hash = entry->device_hash;
                    record.package = entry->package;
                    record.outcome = DeliveryOutcome::Permanent;
                    record.base_attempts = entry->attempts;
                    record.attempts_after = entry->attempts;
                    outcomes[entry->id] = std::move(record);
                    continue;
                }
                const long long request_timeout_ms =
                    std::min<long long>(static_cast<long long>(config.timeout_seconds) * 1000LL,
                                        remaining);
                DeliveryOutcome outcome = DeliveryOutcome::Retry;
                if (!post_payload(config, payload, request_timeout_ms, cancel, outcome))
                    break;  // cancelled: leave this entry untouched
                PendingOutcome record;
                record.id = entry->id;
                record.endpoint = entry->endpoint;
                record.device_hash = entry->device_hash;
                record.package = entry->package;
                record.outcome = outcome;
                record.base_attempts = entry->attempts;
                if (outcome == DeliveryOutcome::Retry) {
                    record.attempts_after = std::min(entry->attempts + 1, 1000000);
                    record.next_attempt_at = next_attempt_after_failure(
                        record.attempts_after, config, current_epoch_seconds_ceiling());
                } else {
                    record.attempts_after = entry->attempts;
                }
                outcomes[entry->id] = std::move(record);
            }
            if (!outcomes.empty()) {
                std::vector<std::string> resolved;
                // Retry only the local write-back for brief lock contention,
                // within the same monotonic flush budget, without re-sending
                // network requests or advancing attempts again. On timeout or
                // a read/disk error abandon the write-back and keep the queue.
                for (;;) {
                    const QueueApplyResult applied =
                        apply_outcomes_to_queue_checked(state_dir, outcomes, resolved);
                    if (applied == QueueApplyResult::Applied) break;
                    if (applied != QueueApplyResult::Busy) break;
                    if (cancel && cancel->load(std::memory_order_acquire)) break;
                    const auto now_steady = std::chrono::steady_clock::now();
                    if (now_steady >= deadline) break;
                    const long long remaining_ms =
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - now_steady)
                            .count();
                    const long long sleep_ms =
                        std::min<long long>(kWritebackLockRetryMs,
                                            std::max<long long>(1, remaining_ms));
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(sleep_ms));
                }
            }
        } catch (...) {
        }
        release_lock_file(flush_fd);
    } catch (...) {
    }
}

}  // namespace

void flush_pending_reports(const fs::path &state_dir)
{
    flush_pass(state_dir, nullptr, kDefaultFlushBudgetMs);
}

void request_async_flush(const fs::path &state_dir)
{
    try {
        const ReportConfig config = load_report_config();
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

}  // namespace install_report
}  // namespace appstore
