/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_curl_multi.hpp"
#include "appstore_install_report.hpp"
#include "appstore_native.hpp"
#include "appstore_package_stream.hpp"
#include "appstore_process_entry.hpp"
#include "package_cancel_marker.hpp"

// Native registry, networking, cache, and package-management backend.

#include "cp0_lvgl_app.h"
#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <csignal>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <grp.h>
#include <iomanip>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <sys/file.h>
#include <pwd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/stat.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include <openssl/evp.h>
#include <openssl/sha.h>

namespace appstore {
namespace {

using json = nlohmann::json;
namespace fs = std::filesystem;
using package_stream::apply_child_locale;

constexpr const char *kDefaultUrl = "https://cardputer.cc/generated/registry.json";
constexpr const char *kDefaultName = "CardputerZero Hub";
constexpr const char *kCnUrl = "https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json";
constexpr const char *kCnName = "CardputerZero Hub CN";

std::mutex g_state_mutex;
std::atomic<bool> g_sync_cancel{false};
std::atomic<bool> g_package_cancel{false};
std::atomic<bool> g_ui_backend_context{false};
std::mutex g_status_mutex;
json g_sync_status = {{"running", false}, {"cancel_requested", false}, {"url", ""},
                      {"detail", "Idle"}, {"percent", -1}, {"phase", "idle"}, {"updated_at", ""}};

std::string env_or(const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    return value && value[0] ? value : fallback;
}

fs::path expand_home(std::string value)
{
    if (value.rfind("~/", 0) == 0) value = env_or("HOME", ".") + value.substr(1);
    return value;
}

fs::path state_dir() { return expand_home(env_or("M5APPSTORE_STATE_DIR", "~/.local/share/cardputerzero-appstore")); }
fs::path cache_dir() { return expand_home(env_or("M5APPSTORE_CACHE_DIR", "~/.cache/cardputerzero-appstore")); }
fs::path app_root() { return expand_home(env_or("M5APPSTORE_APP_ROOT", "/usr/share/APPLaunch")); }
fs::path config_path() { return state_dir() / "registries.json"; }
fs::path installed_path() { return state_dir() / "installed.json"; }
fs::path pending_path() { return state_dir() / "pending-package.json"; }
fs::path completed_path() { return state_dir() / "completed-package.json"; }

void trigger_install_report_after_install(install_report::RecordOutcome outcome)
{
    try {
        if (g_ui_backend_context.load()) {
            if (outcome != install_report::RecordOutcome::Skipped)
                install_report::request_async_flush(state_dir());
        } else if (outcome != install_report::RecordOutcome::Skipped) {
            // Short-lived CLI: persist first, then notify the user timer or
            // hand delivery to a detached one-shot helper so the successful
            // install never waits on network.
            install_report::request_detached_flush(state_dir());
        }
    } catch (...) {
    }
}

void trigger_install_report_controlled_flush()
{
    try {
        if (g_ui_backend_context.load())
            install_report::request_async_flush(state_dir());
        else
            install_report::flush_pending_reports(state_dir());
    } catch (...) {
    }
}

fs::path privileged_pending_path()
{
    if (const char *configured = std::getenv("M5APPSTORE_STATE_DIR"); configured && configured[0])
        return expand_home(configured) / "pending-package.json";
    if (const char *sudo_uid = std::getenv("SUDO_UID"); sudo_uid && sudo_uid[0]) {
        char *end = nullptr;
        const unsigned long value = std::strtoul(sudo_uid, &end, 10);
        if (end && *end == '\0') {
            if (const passwd *user = getpwuid(static_cast<uid_t>(value));
                user && user->pw_dir && user->pw_dir[0])
                return fs::path(user->pw_dir) / ".local/share/cardputerzero-appstore/pending-package.json";
        }
    }
    return pending_path();
}

std::string now_text()
{
    std::time_t now = std::time(nullptr);
    std::tm tm {};
    localtime_r(&now, &tm);
    char out[40] = {};
    std::strftime(out, sizeof(out), "%Y-%m-%dT%H:%M:%S%z", &tm);
    return out;
}

std::string field(const json &value)
{
    if (value.is_null()) return "";
    if (value.is_string()) return value.get<std::string>();
    if (value.is_boolean()) return value.get<bool>() ? "1" : "0";
    if (value.is_number()) return value.dump();
    return value.dump();
}

std::string escape_tsv(const std::string &value)
{
    std::string out;
    for (char ch : value) {
        if (ch == '\\') out += "\\\\";
        else if (ch == '\t') out += "\\t";
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') out += "\\r";
        else out += ch;
    }
    return out;
}

template <typename... Args>
void emit(std::ostringstream &out, Args &&...args)
{
    bool first = true;
    auto append = [&](const auto &arg) {
        if (!first) out << '\t';
        first = false;
        out << escape_tsv(field(json(arg)));
    };
    (append(std::forward<Args>(args)), ...);
    out << '\n';
}

json read_json(const fs::path &path, json fallback = json::object())
{
    try {
        std::ifstream input(path);
        if (!input) return fallback;
        json value;
        input >> value;
        return value;
    } catch (...) {
        return fallback;
    }
}

void write_json(const fs::path &path, const json &value)
{
    fs::create_directories(path.parent_path());
    fs::path temporary = path;
    temporary += ".tmp";
    struct stat existing {};
    const bool preserve_mode = ::stat(path.c_str(), &existing) == 0;
    try {
        {
            std::ofstream output(temporary, std::ios::trunc);
            if (!output) throw std::runtime_error("unable to write " + path.string());
            output << std::setw(2) << value << '\n';
            output.flush();
            if (!output) throw std::runtime_error("unable to flush " + path.string());
        }
        const int temporary_fd = ::open(temporary.c_str(), O_RDONLY);
        if (temporary_fd < 0 || ::fsync(temporary_fd) != 0) {
            if (temporary_fd >= 0) ::close(temporary_fd);
            throw std::runtime_error("unable to sync " + path.string());
        }
        ::close(temporary_fd);
        if (preserve_mode && ::chmod(temporary.c_str(), existing.st_mode & 07777) != 0) {
            throw std::runtime_error("unable to preserve permissions for " + path.string());
        }
        fs::rename(temporary, path);
        const int directory_fd = ::open(path.parent_path().c_str(), O_RDONLY | O_DIRECTORY);
        if (directory_fd >= 0) {
            ::fsync(directory_fd);
            ::close(directory_fd);
        }
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

void ensure_dirs()
{
    fs::create_directories(state_dir());
    fs::create_directories(cache_dir() / "icons");
    fs::create_directories(cache_dir() / "screenshots");
    fs::create_directories(cache_dir() / "downloads");
    for (const fs::path &path : {config_path(), installed_path(), pending_path(), completed_path()}) {
        const fs::path temporary = path.string() + ".tmp";
        std::error_code ignored;
        const auto modified = fs::last_write_time(temporary, ignored);
        if (!ignored && fs::file_time_type::clock::now() - modified > std::chrono::hours(1))
            fs::remove(temporary, ignored);
    }
}

std::string hex_digest(const unsigned char *data, size_t size)
{
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (size_t i = 0; i < size; ++i) out << std::setw(2) << static_cast<unsigned>(data[i]);
    return out.str();
}

std::string sha1_text(const std::string &value)
{
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char *>(value.data()), value.size(), digest);
    return hex_digest(digest, sizeof(digest));
}

std::string file_digest(const fs::path &path, const EVP_MD *algorithm, const char *name)
{
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("unable to read download");
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx || EVP_DigestInit_ex(ctx, algorithm, nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error(std::string("unable to initialize ") + name + " verification");
    }
    char buffer[1024 * 1024];
    while (input) {
        input.read(buffer, sizeof(buffer));
        if (input.gcount() > 0 &&
            EVP_DigestUpdate(ctx, buffer, static_cast<size_t>(input.gcount())) != 1) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error(std::string("unable to update ") + name + " verification");
        }
    }
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    if (EVP_DigestFinal_ex(ctx, digest, &digest_size) != 1) {
        EVP_MD_CTX_free(ctx);
        throw std::runtime_error(std::string("unable to finish ") + name + " verification");
    }
    EVP_MD_CTX_free(ctx);
    return hex_digest(digest, digest_size);
}

std::string md5_file(const fs::path &path)
{
    return file_digest(path, EVP_md5(), "md5");
}

std::string sha256_file(const fs::path &path)
{
    return file_digest(path, EVP_sha256(), "sha256");
}

std::string normalize_hex_digest(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

bool valid_hex_digest(const std::string &value, size_t length)
{
    return value.size() == length &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) {
               return std::isxdigit(ch) != 0;
           });
}

struct PackageDigest {
    std::string sha256;
    std::string md5;

    bool any() const { return !sha256.empty() || !md5.empty(); }
};

// Extract the expected package digest from registry metadata. SHA-256 is
// preferred; MD5 remains only for registry entries that do not provide SHA-256
// yet. A malformed hash is rejected instead of silently downgrading.
PackageDigest package_digest_from_download(const json &download)
{
    const std::string sha256 = normalize_hex_digest(field(download.value("sha256", "")));
    const std::string md5 = normalize_hex_digest(
        field(download.value("md5", download.value("md5sum", ""))));
    PackageDigest digest;
    if (!sha256.empty()) {
        if (!valid_hex_digest(sha256, 64))
            throw std::runtime_error("invalid package SHA-256 hash in registry");
        digest.sha256 = sha256;
        // SHA-256 is authoritative when present; keep a valid legacy MD5 for
        // transaction compatibility but never let it override or block SHA-256.
        if (valid_hex_digest(md5, 32)) digest.md5 = md5;
        return digest;
    }
    if (!md5.empty()) {
        if (!valid_hex_digest(md5, 32))
            throw std::runtime_error("invalid package MD5 hash in registry");
        digest.md5 = md5;
    }
    return digest;
}

PackageDigest package_digest_from_pending(const json &pending)
{
    const std::string sha256 = normalize_hex_digest(field(pending.value("expected_sha256", "")));
    const std::string md5 = normalize_hex_digest(field(pending.value("expected_md5", "")));
    PackageDigest digest;
    if (!sha256.empty()) {
        if (!valid_hex_digest(sha256, 64))
            throw std::runtime_error("invalid expected SHA-256 hash in pending transaction");
        digest.sha256 = sha256;
        if (valid_hex_digest(md5, 32)) digest.md5 = md5;
        return digest;
    }
    if (!md5.empty()) {
        if (!valid_hex_digest(md5, 32))
            throw std::runtime_error("invalid expected MD5 hash in pending transaction");
        digest.md5 = md5;
    }
    return digest;
}

std::string package_digest_name(const PackageDigest &digest)
{
    return digest.sha256.empty() ? "MD5" : "SHA-256";
}

bool package_matches_digest(const fs::path &path, const PackageDigest &digest)
{
    if (!digest.sha256.empty()) return sha256_file(path) == digest.sha256;
    if (!digest.md5.empty()) return md5_file(path) == digest.md5;
    return false;
}

std::vector<const char *> argv_view(const std::vector<std::string> &storage)
{
    std::vector<const char *> out;
    for (const auto &item : storage) out.push_back(item.c_str());
    out.push_back(nullptr);
    return out;
}

int bounded_seconds(const char *name, int fallback, int maximum = 1800)
{
    const char *value = std::getenv(name);
    if (!value || !value[0]) return fallback;
    char *end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (!end || *end != '\0' || parsed < 1) return fallback;
    return static_cast<int>(std::min<long>(parsed, maximum));
}

int run_bounded(const std::vector<std::string> &args, int timeout_seconds,
                const std::function<bool()> &should_cancel = {})
{
    if (args.empty()) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setpgid(0, 0);
#ifdef __linux__
        const pid_t parent = getppid();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(128 + SIGTERM);
#endif
        apply_child_locale();
        package_stream::reset_child_signals();
        auto view = argv_view(args);
        execvp(view[0], const_cast<char *const *>(view.data()));
        _exit(127);
    }
    setpgid(pid, pid);
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(std::max(1, timeout_seconds));
    auto stop_child = [&]() {
        kill(-pid, SIGTERM);
        const auto kill_deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(2);
        for (;;) {
            const pid_t terminated = waitpid(pid, &status, WNOHANG);
            if (terminated == pid || (terminated < 0 && errno != EINTR)) return;
            if (std::chrono::steady_clock::now() >= kill_deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        kill(-pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    };
    for (;;) {
        const pid_t waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) break;
        if (waited < 0 && errno != EINTR) return -1;
        if (should_cancel && should_cancel()) {
            stop_child();
            return package_stream::kCancelledExitCode;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            stop_child();
            return 124;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

int run_cancellable(const std::vector<std::string> &args, const std::atomic<bool> &cancel,
                    int timeout_seconds = 900)
{
    if (args.empty()) return -1;
    if (cancel.load()) return 130;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        setpgid(0, 0);
#ifdef __linux__
        const pid_t parent = getppid();
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(128 + SIGTERM);
#endif
        apply_child_locale();
        package_stream::reset_child_signals();
        auto view = argv_view(args);
        execvp(view[0], const_cast<char *const *>(view.data()));
        _exit(127);
    }
    setpgid(pid, pid);
    int status = 0;
    for (;;) {
        const pid_t waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid) break;
        if (waited < 0 && errno != EINTR) return -1;
        if (cancel.load() || std::chrono::steady_clock::now() >= deadline) {
            const int result = cancel.load() ? 130 : 124;
            kill(-pid, SIGTERM);
            const auto kill_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
            do {
                const pid_t terminated = waitpid(pid, &status, WNOHANG);
                if (terminated == pid || (terminated < 0 && errno != EINTR)) return result;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            } while (std::chrono::steady_clock::now() < kill_deadline);
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}

std::pair<int, std::string> capture(const std::vector<std::string> &args, size_t limit = 1024 * 1024)
{
    if (args.empty()) return {-1, ""};
    int pipes[2];
    if (pipe(pipes) != 0) return {-1, ""};
    pid_t pid = fork();
    if (pid == 0) {
        close(pipes[0]);
        dup2(pipes[1], STDOUT_FILENO);
        dup2(pipes[1], STDERR_FILENO);
        close(pipes[1]);
        apply_child_locale();
        package_stream::reset_child_signals();
        auto view = argv_view(args);
        execvp(view[0], const_cast<char *const *>(view.data()));
        _exit(127);
    }
    close(pipes[1]);
    std::string output;
    char buffer[4096];
    ssize_t count = 0;
    while ((count = read(pipes[0], buffer, sizeof(buffer))) > 0)
        if (output.size() < limit) output.append(buffer, std::min<size_t>(count, limit - output.size()));
    close(pipes[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, output};
}

json builtin_registry(const std::string &region)
{
    bool cn = region == "CN";
    return {{"name", cn ? kCnName : kDefaultName}, {"url", cn ? kCnUrl : kDefaultUrl},
            {"enabled", true}, {"builtin", true}, {"region", cn ? "CN" : "default"}};
}

// Auto follows the system timezone name.  Only Chinese IANA zones select the
// CN mirror; other UTC+08:00 zones (Asia/Singapore, Australia/Perth, ...) keep
// using the default registry.  The name comes from TZ, /etc/timezone, or
// /etc/localtime, so no network lookup and no external IP disclosure are needed.
std::string trimmed_copy(std::string value)
{
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.erase(0, 1);
    return value;
}

std::string timezone_from_zoneinfo_path(const std::string &value)
{
    const std::string marker = "zoneinfo/";
    const size_t position = value.find(marker);
    return position == std::string::npos ? "" : value.substr(position + marker.size());
}

std::string local_timezone_name()
{
    if (const char *environment = std::getenv("TZ"); environment && environment[0]) {
        std::string value = trimmed_copy(environment);
        if (!value.empty() && value.front() == ':') value.erase(value.begin());
        if (!value.empty()) {
            if (value.front() == '/') {
                const std::string zone = timezone_from_zoneinfo_path(value);
                if (!zone.empty()) return zone;
            }
            return value;
        }
    }
    std::ifstream timezone_file("/etc/timezone");
    std::string value;
    if (std::getline(timezone_file, value)) {
        value = trimmed_copy(value);
        if (!value.empty()) return value;
    }
    std::error_code error;
    const fs::path symlink = fs::read_symlink("/etc/localtime", error);
    if (!error) {
        const std::string zone = timezone_from_zoneinfo_path(symlink.lexically_normal().string());
        if (!zone.empty()) return zone;
    }
    error.clear();
    const fs::path canonical = fs::canonical("/etc/localtime", error);
    if (!error) {
        const std::string zone = timezone_from_zoneinfo_path(canonical.string());
        if (!zone.empty()) return zone;
    }
    return "";
}

bool timezone_is_china()
{
    static const std::set<std::string> china_zones = {
        "Asia/Shanghai", "Asia/Chongqing", "Asia/Harbin",
        "Asia/Urumqi", "Asia/Kashgar", "Asia/Hong_Kong", "Asia/Macau", "PRC"};
    return china_zones.count(local_timezone_name()) != 0;
}

std::string auto_region_preference()
{
    return timezone_is_china() ? "CN" : "default";
}

json normalize_config(const json &config)
{
    auto string_setting = [&](const char *key, const char *fallback) -> std::string {
        return config.is_object() && config.contains(key) && config[key].is_string()
            ? config[key].get<std::string>() : fallback;
    };
    std::string region = string_setting("region", "auto");
    if (region != "auto" && region != "CN" && region != "default") region = "auto";
    std::string active = string_setting("active_region", "default");
    if (active != "CN" && active != "default") active = "default";
    if (region != "auto") active = region;
    return {{"region", region}, {"active_region", active},
            {"registries", json::array({builtin_registry(active)})}};
}

json load_config()
{
    return normalize_config(read_json(config_path()));
}

class RegistryLock {
public:
    explicit RegistryLock(const char *name, bool exclusive_sync = false)
    {
        fd_ = ::open((state_dir() / name).c_str(), O_CREAT | O_RDWR, 0644);
        if (fd_ < 0) throw std::runtime_error("unable to open registry lock");
        while (flock(fd_, LOCK_EX | (exclusive_sync ? LOCK_NB : 0)) != 0) {
            if (errno == EINTR) continue;
            ::close(fd_);
            throw std::runtime_error(exclusive_sync ? "catalog sync already running" : "unable to lock registry config");
        }
    }
    ~RegistryLock() { flock(fd_, LOCK_UN); ::close(fd_); }
    RegistryLock(const RegistryLock &) = delete;
    RegistryLock &operator=(const RegistryLock &) = delete;
private:
    int fd_;
};

uint64_t config_revision()
{
    const json config = read_json(config_path());
    return config.is_object() && config.contains("_revision") && config["_revision"].is_number_unsigned()
        ? config["_revision"].get<uint64_t>() : 0;
}

// Callers hold registry-config.lock, including read/modify/write operations.
void save_config(const json &config)
{
    json saved = config;
    saved["_revision"] = config_revision() + 1;
    write_json(config_path(), saved);
}

fs::path registry_cache(const std::string &url)
{
    return cache_dir() / ("registry-" + sha1_text(url).substr(0, 16) + ".json");
}

void clear_registry_cache()
{
    std::error_code error;
    for (const fs::path &folder : {cache_dir() / "icons", cache_dir() / "screenshots"}) {
        fs::remove_all(folder, error);
        if (error) throw std::runtime_error("unable to clear registry media cache: " + error.message());
        fs::create_directories(folder);
    }
    for (const auto &entry : fs::directory_iterator(cache_dir())) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("registry-", 0) == 0 && entry.path().extension() == ".json")
            fs::remove(entry.path());
    }
}

std::string url_root(const std::string &url)
{
    size_t slash = url.rfind('/');
    return slash == std::string::npos ? url : url.substr(0, slash + 1);
}

bool starts_with_ascii_case_insensitive(const std::string &value, const char *prefix)
{
    size_t index = 0;
    for (; prefix[index] != '\0'; ++index) {
        if (index >= value.size()) return false;
        if (std::tolower(static_cast<unsigned char>(value[index])) !=
            std::tolower(static_cast<unsigned char>(prefix[index])))
            return false;
    }
    return true;
}

bool is_https_url(const std::string &url)
{
    return starts_with_ascii_case_insensitive(url, "https://");
}

bool is_http_url(const std::string &url)
{
    return starts_with_ascii_case_insensitive(url, "http://");
}

std::string absolute_url(const std::string &base, const std::string &ref)
{
    if (ref.empty()) return {};
    if (is_https_url(ref)) return ref;
    if (is_http_url(ref) || ref.find("://") != std::string::npos) return {};
    std::string resolved;
    if (ref[0] == '/') {
        size_t scheme = base.find("://");
        size_t host_end = scheme == std::string::npos ? std::string::npos : base.find('/', scheme + 3);
        resolved = (host_end == std::string::npos ? base : base.substr(0, host_end)) + ref;
    } else {
        resolved = url_root(base) + ref;
    }
    return is_https_url(resolved) ? resolved : std::string{};
}

void update_status(bool running, const std::string &url, const std::string &detail, int percent,
                   const std::string &phase)
{
    std::lock_guard<std::mutex> lock(g_status_mutex);
    g_sync_status = {{"running", running}, {"cancel_requested", g_sync_cancel.load()}, {"url", url},
                     {"detail", detail}, {"percent", percent}, {"phase", phase}, {"updated_at", now_text()}};
}

void curl_download(const std::string &url, const fs::path &destination, bool resume = false,
                   const std::atomic<bool> *cancel = nullptr, int timeout_seconds = 900)
{
    if (!is_https_url(url))
        throw std::runtime_error("refusing non-HTTPS download URL: " + url);
    fs::create_directories(destination.parent_path());
    std::vector<std::string> args = {"curl", "-fL",
                                     "--proto", "=https",
                                     "--proto-redir", "=https",
                                     "--connect-timeout", "10",
                                     "--max-time", std::to_string(timeout_seconds),
                                     "-A", "CardputerZero-AppStore/0.1"};
    if (resume) args.insert(args.end(), {"-C", "-"});
    args.insert(args.end(), {"-o", destination.string(), url});
    const int result = cancel ? run_cancellable(args, *cancel, timeout_seconds) : capture(args, 64 * 1024).first;
    if (result != 0) {
        if (cancel && cancel->load()) throw std::runtime_error("package operation cancelled");
        throw std::runtime_error("download failed (curl " + std::to_string(result) + "): " + url);
    }
}

// Fallback transport: the curl subprocess. Used when the libcurl multi worker is
// not available and whenever M5APPSTORE_HTTP_TRANSPORT=curl (integration tests
// and manual fallback). Child processes keep cancellation prompt because
// run_cancellable kills the process group when the cancel flag is raised.
std::vector<bool> curl_subprocess_download_batch(const std::vector<CurlDownload> &downloads,
                                                 const std::atomic<bool> *cancel, int timeout_seconds)
{
    std::vector<char> completed(downloads.size(), 0);
    std::atomic<size_t> cursor{0};
    auto worker = [&]() {
        for (;;) {
            const size_t index = cursor.fetch_add(1);
            if (index >= downloads.size()) return;
            if (cancel && cancel->load()) return;
            try {
                curl_download(downloads[index].url, fs::path(downloads[index].destination), false, cancel,
                              timeout_seconds);
                completed[index] = 1;
            } catch (...) {
            }
        }
    };
    const size_t thread_count = std::min<size_t>(6, downloads.size());
    std::vector<std::thread> threads;
    threads.reserve(thread_count);
    for (size_t i = 0; i < thread_count; ++i) threads.emplace_back(worker);
    for (auto &thread : threads) thread.join();
    std::vector<bool> succeeded(downloads.size(), false);
    for (size_t i = 0; i < downloads.size(); ++i) succeeded[i] = completed[i] != 0;
    return succeeded;
}

std::vector<bool> http_download_batch(const std::vector<CurlDownload> &downloads,
                                      const std::atomic<bool> *cancel = nullptr, int timeout_seconds = 30)
{
    std::vector<bool> succeeded(downloads.size(), false);
    if (downloads.empty()) return succeeded;
    if (env_or("M5APPSTORE_HTTP_TRANSPORT", "") != "curl") {
        std::vector<bool> results = curl_multi_download_batch(downloads, cancel, timeout_seconds);
        if (results.size() == downloads.size()) return results;
    }
    return curl_subprocess_download_batch(downloads, cancel, timeout_seconds);
}

json request_json(const std::string &url)
{
    if (!is_https_url(url))
        throw std::runtime_error("refusing non-HTTPS registry URL: " + url);
    fs::path temp = cache_dir() / ("request-" + sha1_text(url).substr(0, 16) + ".json.tmp");
    std::error_code ec;
    fs::remove(temp, ec);
    try {
        if (g_sync_cancel) throw std::runtime_error("sync cancelled");
        const int timeout = bounded_seconds("M5APPSTORE_CATALOG_TIMEOUT", 15, 30);
        auto result = http_download_batch({{url, temp.string()}}, &g_sync_cancel, timeout);
        if (g_sync_cancel) throw std::runtime_error("sync cancelled");
        if (result.empty() || !result[0]) throw std::runtime_error("download failed: " + url);
        json value = read_json(temp, nullptr);
        fs::remove(temp, ec);
        if (!value.is_object()) throw std::runtime_error("invalid JSON response: " + url);
        return value;
    } catch (...) {
        fs::remove(temp, ec);
        throw;
    }
}

std::vector<std::string> string_list(const json &value)
{
    std::vector<std::string> out;
    if (value.is_array()) {
        for (const auto &item : value)
            if (!item.is_null()) out.push_back(field(item));
    } else if (value.is_string()) {
        out.push_back(value.get<std::string>());
    }
    return out;
}

std::string dependencies_text(const json &app)
{
    std::vector<std::string> dependencies;
    auto append_unique = [&](const json &value) {
        for (const auto &dependency : string_list(value)) {
            if (std::find(dependencies.begin(), dependencies.end(), dependency) == dependencies.end())
                dependencies.push_back(dependency);
        }
    };
    if (app.contains("app") && app["app"].is_object())
        append_unique(app["app"].value("dependencies", json::array()));
    append_unique(app.value("dependencies", json::array()));
    std::ostringstream out;
    for (size_t index = 0; index < dependencies.size(); ++index) {
        if (index) out << ',';
        out << dependencies[index];
    }
    return out.str();
}

std::string clean_json_url(const std::string &url)
{
    size_t marker = url.find("_cz_appstore_ts=");
    if (marker == std::string::npos) return url;
    size_t separator = marker > 0 ? marker - 1 : marker;
    std::string cleaned = url.substr(0, separator);
    size_t tail = url.find('&', marker);
    if (tail != std::string::npos) cleaned += url.substr(tail);
    return cleaned;
}

std::string registry_site_root(const std::string &index_url)
{
    const std::string clean = clean_json_url(index_url);
    size_t generated = clean.find("/generated/");
    if (generated != std::string::npos) return clean.substr(0, generated + 1);
    return url_root(clean);
}

std::string full_registry_url(const std::string &index_url)
{
    const std::string clean = clean_json_url(index_url);
    size_t query = clean.find('?');
    const std::string path = clean.substr(0, query);
    if (fs::path(path).extension() == ".json") return clean;
    return (clean.empty() || clean.back() == '/' ? clean : clean + '/') + "registry.json";
}

std::string app_key(const json &app)
{
    for (const char *key : {"uuid", "share_code", "id", "title"}) {
        const auto it = app.find(key);
        if (it == app.end() || !it->is_string()) continue;
        const std::string value = it->get<std::string>();
        if (!value.empty()) return value;
    }
    return "";
}

std::string locale()
{
    std::string fallback = env_or("LANG", "en");
    std::string value = env_or("M5APPSTORE_LOCALE", fallback.c_str());
    if (value.rfind("zh", 0) == 0) return value.find("TW") != std::string::npos ? "zh-TW" : "zh-CN";
    if (value.rfind("ja", 0) == 0) return "ja";
    return "en";
}

std::string localized(const json &app, const std::string &name)
{
    for (const char *container : {"i18n", "locales"}) {
        if (!app.contains(container) || !app[container].is_object()) continue;
        for (const auto &lang : {locale(), std::string("en"), std::string("zh-CN")}) {
            if (app[container].contains(lang) && app[container][lang].is_object()) {
                std::string value = app[container][lang].value(name, "");
                if (!value.empty()) return value;
            }
        }
    }
    return app.value(name, "");
}

json merge_apps(const std::vector<json> &records)
{
    std::map<std::string, json> merged;
    for (const auto &record : records) {
        json full_by_key = json::object();
        for (const auto &app : record.value("full", json::object()).value("apps", json::array()))
            if (app.is_object() && !app_key(app).empty()) full_by_key[app_key(app)] = app;
        std::set<std::string> indexed_keys;
        for (const auto &item : record.value("index", json::object()).value("apps", json::array())) {
            if (!item.is_object() || app_key(item).empty()) continue;
            const std::string key = app_key(item);
            json app = full_by_key.value(key, json::object());
            for (auto field = item.begin(); field != item.end(); ++field)
                if (!field.value().is_null() && field.value() != "" && field.value() != json::array())
                    app[field.key()] = field.value();
            app["_registry_name"] = record.value("name", "");
            app["_registry_url"] = record.value("url", "");
            app["_registry_status"] = record.value("status", "");
            app["_icon_local"] = record.value("icons", json::object()).value(key, "");
            app["_screenshots_local"] = record.value("screenshots", json::object()).value(key, json::array());
            merged[key] = app;
            indexed_keys.insert(key);
        }
        for (auto item : record.value("full", json::object()).value("apps", json::array())) {
            const std::string key = item.is_object() ? app_key(item) : "";
            if (key.empty() || indexed_keys.count(key) || merged.count(key)) continue;
            item["_registry_name"] = record.value("name", "");
            item["_registry_url"] = record.value("url", "");
            item["_registry_status"] = record.value("status", "");
            item["_icon_local"] = record.value("icons", json::object()).value(key, "");
            item["_screenshots_local"] = record.value("screenshots", json::object()).value(key, json::array());
            merged[key] = item;
        }
    }
    json out = json::array();
    for (auto &[key, app] : merged) out.push_back(app);
    std::sort(out.begin(), out.end(), [](const json &a, const json &b) {
        if (a.value("featured", false) != b.value("featured", false)) return a.value("featured", false);
        return localized(a, "title") < localized(b, "title");
    });
    return out;
}

std::vector<json> load_records(bool sync_if_empty);
std::string dispatch(const std::vector<std::string> &args, int &rc);
void select_region(json &config, const std::string &region);

std::string media_cache(const std::string &registry_url, const std::string &ref, const char *folder)
{
    if (ref.empty()) return "";
    std::string url = absolute_url(registry_site_root(registry_url), ref);
    if (url.empty()) return "";
    std::string extension = fs::path(url.substr(0, url.find('?'))).extension().string();
    if (extension.empty() || extension.size() > 8) extension = ".png";
    fs::path destination = cache_dir() / folder / (sha1_text(url).substr(0, 16) + extension);
    if (!fs::exists(destination)) curl_download(url, destination);
    return destination.string();
}

struct ArtworkTask {
    std::string app;
    bool screenshot = false;
    CurlDownload download;
};

ArtworkTask artwork_task(const std::string &registry_url, const std::string &ref,
                         const std::string &app, bool screenshot)
{
    std::string media_url = absolute_url(registry_site_root(registry_url), ref);
    if (media_url.empty()) return {app, screenshot, {}};
    std::string extension = fs::path(media_url.substr(0, media_url.find('?'))).extension().string();
    if (extension.empty() || extension.size() > 8) extension = ".png";
    fs::path destination = cache_dir() / (screenshot ? "screenshots" : "icons") /
        (sha1_text(media_url).substr(0, 16) + extension);
    return {app, screenshot, {media_url, destination.string()}};
}

bool usable_catalog(const json &catalog)
{
    if (!catalog.is_object() || !catalog.contains("apps") || !catalog["apps"].is_array()) return false;
    for (const auto &app : catalog["apps"]) {
        if (!app.is_object()) return false;
        bool identified = false;
        for (const char *key : {"uuid", "share_code", "id", "title"}) {
            if (!app.contains(key)) continue;
            if (!app[key].is_string()) return false;
            identified = identified || !app[key].get<std::string>().empty();
        }
        if (!identified) return false;
    }
    return true;
}

json failed_registry(const json &source, const std::string &error)
{
    const std::string url = source.value("url", "");
    json record = read_json(registry_cache(url));
    if (record.is_object() && usable_catalog(record.value("index", json()))) {
        record["status"] = "cached";
    } else {
        record = {{"index", json::object()}, {"full", json::object()}, {"status", "error"}};
    }
    record["name"] = source.value("name", url);
    record["url"] = url;
    record["error"] = error;
    record["last_attempt_at"] = now_text();
    write_json(registry_cache(url), record);
    return record;
}

json sync_registry(const json &source, const json &index)
{
    std::string url = source.value("url", "");
    json record = {{"name", source.value("name", url)}, {"url", url}, {"status", "ok"},
                   {"synced_at", now_text()}, {"index", json::object()}, {"full", json::object()},
                   {"icons", json::object()}, {"screenshots", json::object()}};
    try {
        if (g_sync_cancel) throw std::runtime_error("sync cancelled");
        record["index"] = index;
        std::string full_url = full_registry_url(url);
        try {
            json full = full_url == url ? index : request_json(full_url);
            if (!usable_catalog(full)) throw std::runtime_error("invalid full catalog");
            record["full"] = std::move(full);
            // Exercise the same merge/sort rules before retaining optional metadata.
            merge_apps({record});
        } catch (...) { record["full"] = json::object(); }

        json apps = record["full"].value("apps", json::array());
        if (apps.empty()) apps = index.value("apps", json::array());
        std::vector<ArtworkTask> pending_artwork;
        for (size_t i = 0; i < apps.size(); ++i) {
            if (g_sync_cancel) throw std::runtime_error("sync cancelled");
            const json &app = apps[i];
            if (!app.is_object() || app_key(app).empty()) continue;
            const json assets = app.contains("assets") && app["assets"].is_object()
                ? app["assets"] : json::object();
            std::string icon;
            if (app.contains("icon") && app["icon"].is_string()) icon = app["icon"].get<std::string>();
            else if (assets.contains("icon") && assets["icon"].is_string()) icon = assets["icon"].get<std::string>();
            if (!icon.empty()) {
                ArtworkTask task = artwork_task(url, icon, app_key(app), false);
                if (task.download.url.empty()) continue;
                if (fs::exists(task.download.destination) && fs::file_size(task.download.destination) > 0)
                    record["icons"][task.app] = task.download.destination;
                else
                    pending_artwork.push_back(std::move(task));
            }
        }
        constexpr size_t kArtworkConcurrency = 6;
        for (size_t begin = 0; begin < pending_artwork.size(); begin += kArtworkConcurrency) {
            if (g_sync_cancel) throw std::runtime_error("sync cancelled");
            const size_t end = std::min(pending_artwork.size(), begin + kArtworkConcurrency);
            const int progress = 15 + static_cast<int>(75 * end / std::max<size_t>(1, pending_artwork.size()));
            update_status(true, url, "Caching app artwork", progress, "assets");
            std::vector<CurlDownload> downloads;
            for (size_t i = begin; i < end; ++i) downloads.push_back(pending_artwork[i].download);
            const auto results = http_download_batch(downloads, &g_sync_cancel);
            if (g_sync_cancel) throw std::runtime_error("sync cancelled");
            for (size_t offset = 0; offset < results.size(); ++offset) {
                if (!results[offset]) continue;
                const ArtworkTask &task = pending_artwork[begin + offset];
                record["icons"][task.app] = task.download.destination;
            }
        }
        write_json(registry_cache(url), record);
    } catch (const std::exception &error) {
        if (g_sync_cancel) return failed_registry(source, "sync cancelled");
        // Catalog retrieval, not optional metadata/artwork, determines source availability.
        record["index"] = index;
        record["full"] = json::object();
        record["error"] = error.what();
        write_json(registry_cache(url), record);
    }
    return record;
}

std::vector<json> sync_all()
{
    RegistryLock sync_lock("registry-sync.lock", true);
    g_sync_cancel = false;
    update_status(true, "", "Loading registry configuration", 0, "config");
    json config;
    uint64_t revision;
    {
        RegistryLock lock("registry-config.lock");
        config = load_config();
        revision = config_revision();
    }
    const json original_config = config;
    const std::string mode = config.value("region", "auto");
    std::vector<std::string> candidates;
    if (mode == "auto") {
        // Auto prefers the mirror matching the local timezone and falls back
        // to the other built-in mirror when that catalog is unusable.
        const std::string preferred = auto_region_preference();
        candidates = {preferred, preferred == "CN" ? "default" : "CN"};
    } else {
        candidates = {mode};
    }
    json catalog;
    json source;
    std::string errors;
    for (const auto &region : candidates) {
        if (g_sync_cancel) break;
        const json candidate = builtin_registry(region);
        const std::string url = candidate.value("url", "");
        update_status(true, url, "Downloading registry catalog", 5, "registry");
        try {
            json fetched = request_json(url + "?_cz_appstore_ts=" + std::to_string(std::time(nullptr)));
            if (!usable_catalog(fetched)) throw std::runtime_error("invalid catalog: " + url);
            catalog = std::move(fetched);
            source = candidate;
            config["active_region"] = region;
            config = normalize_config(config);
            break;
        } catch (const std::exception &error) {
            if (!errors.empty()) errors += "; ";
            errors += error.what();
        }
    }
    json record;
    if (source.is_object() && !g_sync_cancel) record = sync_registry(source, catalog);
    {
        RegistryLock lock("registry-config.lock");
        if (config_revision() != revision || load_config() != original_config) {
            update_status(false, "", "Sync superseded by registry selection", -1, "cancelled");
            throw std::runtime_error("sync superseded by registry selection");
        }
        if (g_sync_cancel || !record.is_object()) {
            // Cancellation must not abandon the old source for an incomplete replacement.
            record = failed_registry(original_config["registries"][0],
                g_sync_cancel ? "sync cancelled" : "No registry could be reached: " + errors);
        } else if (record.value("status", "") == "ok") {
            // Publish the source only after its usable catalog has been persisted.
            save_config(config);
        }
    }
    record["cancelled"] = g_sync_cancel.load();
    const bool ok = record.value("status", "") == "ok" && !g_sync_cancel;
    update_status(false, "", g_sync_cancel ? "Sync cancelled" :
                  (ok ? "Catalog synced" : "No registry could be reached"),
                  ok ? 100 : -1, g_sync_cancel ? "cancelled" : (ok ? "complete" : "error"));
    return {record};
}

std::vector<json> load_records(bool sync_if_empty)
{
    std::vector<json> records;
    const json config = load_config();
    for (const auto &source : config["registries"]) {
        if (!source.value("enabled", true)) continue;
        json record = read_json(registry_cache(source.value("url", "")));
        if (record.is_object() && (record.contains("index") || record.value("status", "") == "error"))
            records.push_back(record);
    }
    if (records.empty() && sync_if_empty) records = sync_all();
    return records;
}

std::string free_space()
{
    struct statvfs stat {};
    fs::path root = fs::exists(app_root()) ? app_root() : fs::path("/");
    if (statvfs(root.c_str(), &stat) != 0) return "-";
    double bytes = static_cast<double>(stat.f_bavail) * stat.f_frsize;
    std::ostringstream out;
    if (bytes >= 1024.0 * 1024 * 1024) out << std::fixed << std::setprecision(1) << bytes / (1024 * 1024 * 1024) << 'G';
    else out << static_cast<long long>(bytes / (1024 * 1024)) << 'M';
    return out.str();
}

std::string author(const json &app)
{
    if (app.contains("author") && app["author"].is_string())
        return app["author"].get<std::string>();
    if (app.contains("author") && app["author"].is_object()) {
        for (const char *key : {"display_name", "github"}) {
            const auto candidate = app["author"].find(key);
            std::string value = candidate != app["author"].end() && candidate->is_string()
                ? candidate->get<std::string>() : "";
            if (!value.empty()) return value;
        }
    }
    std::string repository;
    if (app.contains("source") && app["source"].is_object())
        repository = app["source"].value("repository", "");
    if (repository.empty())
        repository = app.value("source_repo", app.value("repository", app.value("git_url", "")));
    const std::string https_prefix = "https://github.com/";
    const std::string ssh_prefix = "git@github.com:";
    size_t owner_start = std::string::npos;
    if (repository.rfind(https_prefix, 0) == 0)
        owner_start = https_prefix.size();
    else if (repository.rfind(ssh_prefix, 0) == 0)
        owner_start = ssh_prefix.size();
    if (owner_start != std::string::npos) {
        const size_t owner_end = repository.find('/', owner_start);
        if (owner_end != std::string::npos && owner_end > owner_start)
            return repository.substr(owner_start, owner_end - owner_start);
    }
    return "";
}

json download_meta(const json &app) { return app.value("download", json::object()); }
std::string package_name(const json &app)
{
    json download = download_meta(app);
    return download.value("package", app.value("package", app.value("deb_package", "")));
}
std::string review(const json &app)
{
    if (app.contains("review") && app["review"].is_object()) return app.value("review_status", app["review"].value("status", ""));
    return app.value("review_status", "");
}

struct PackageState {
    bool installed = false;
    std::string version;
    bool known = false;
};

PackageState parse_package_state(std::string status, std::string version)
{
    while (!status.empty() && std::isspace(static_cast<unsigned char>(status.back()))) status.pop_back();
    while (!version.empty() && std::isspace(static_cast<unsigned char>(version.back()))) version.pop_back();
    // A third status character denotes a dpkg error such as Reinst-required.
    // Do not treat that state as a healthy installed package merely because the
    // current-state character is `i`.
    const bool installed = status.size() >= 2 && status[1] == 'i' && status.size() < 3;
    const bool absent = (status.size() == 2 || status.size() == 3) &&
        std::string("uihpr").find(status[0]) != std::string::npos && (status[1] == 'n' || status[1] == 'c');
    return {installed, version, installed || absent};
}

// Each dpkg-query run parses the whole dpkg status file (~0.2 s on the device),
// so listing the catalog queries every package once instead of once per app.
bool g_package_snapshot_active = false;
std::map<std::string, PackageState> g_package_snapshot;

struct PackageSnapshotScope {
    PackageSnapshotScope()
    {
        auto [rc, output] = capture({"dpkg-query", "-W", "-f=${Package}\t${db:Status-Abbrev}\t${Version}\n"});
        if (rc != 0) return; // Fall back to querying each package.
        std::istringstream lines(output);
        std::string line;
        while (std::getline(lines, line)) {
            const size_t first = line.find('\t');
            const size_t second = first == std::string::npos ? first : line.find('\t', first + 1);
            if (second == std::string::npos) continue;
            const std::string name = line.substr(0, first);
            PackageState state = parse_package_state(line.substr(first + 1, second - first - 1),
                                                     line.substr(second + 1));
            // With several architectures of one package, report the installed one.
            auto [entry, inserted] = g_package_snapshot.emplace(name, state);
            if (!inserted && state.installed) entry->second = state;
        }
        g_package_snapshot_active = true;
    }
    ~PackageSnapshotScope()
    {
        g_package_snapshot_active = false;
        g_package_snapshot.clear();
    }
    PackageSnapshotScope(const PackageSnapshotScope &) = delete;
    PackageSnapshotScope &operator=(const PackageSnapshotScope &) = delete;
};

PackageState package_state(const std::string &package)
{
    if (package.empty()) return {false, "", true};
    if (g_package_snapshot_active) {
        // dpkg-query -W lists every package dpkg knows; a missing one is absent.
        const auto entry = g_package_snapshot.find(package);
        return entry == g_package_snapshot.end() ? PackageState{false, "", true} : entry->second;
    }
    auto [rc, output] = capture({"dpkg-query", "-W", "-f=${db:Status-Abbrev}\t${Version}", package}, 8192);
    if (rc != 0) {
        // dpkg-query exits 1 when the package is not known to dpkg.  The
        // accompanying message is translated (e.g. under zh_CN.UTF-8), so the
        // exit code is the only stable signal.
        return {false, "", rc == 1};
    }
    size_t tab = output.find('\t');
    return parse_package_state(tab == std::string::npos ? output : output.substr(0, tab),
                               tab == std::string::npos ? "" : output.substr(tab + 1));
}

PackageState effective_package_state(const std::string &package)
{
    PackageState state = package_state(package);
    const json pending = read_json(pending_path());
    if (!pending.is_object() || pending.value("package", "") != package)
        return state;
    if (pending.value("helper_completed", false)) return state;
    const bool was_installed = pending.value("previously_installed", false);
    return {was_installed, was_installed ? pending.value("previous_version", "") : "", true};
}

bool package_state_unchanged(const json &pending, const PackageState &state)
{
    if (!state.known) return false;
    if (!pending.contains("previously_installed") || !pending["previously_installed"].is_boolean()) return false;
    if (!pending["previously_installed"].get<bool>()) return !state.installed;
    const std::string previous = pending.value("previous_version", "");
    return state.installed && !previous.empty() && state.version == previous;
}

std::vector<std::string> package_files(const std::string &package)
{
    auto result = capture({"dpkg-query", "-L", package}, 1024 * 1024);
    if (result.first != 0) throw std::runtime_error("unable to inspect installed package files");
    std::vector<std::string> files;
    std::istringstream lines(result.second);
    std::string line;
    while (std::getline(lines, line)) if (!line.empty() && line.front() == '/') files.push_back(line);
    return files;
}

std::string applaunch_exec(const json &app)
{
    if (app.contains("app") && app["app"].is_object() && app["app"].contains("applaunch") &&
        app["app"]["applaunch"].is_object())
        return app["app"]["applaunch"].value("exec", "");
    return "";
}

json installed_records()
{
    json value = read_json(installed_path());
    return value.is_object() ? value : json::object();
}

bool installed(const json &app)
{
    auto state = effective_package_state(package_name(app));
    if (!package_name(app).empty()) return state.installed;
    return installed_records().contains(app_key(app));
}

json find_app(const std::string &wanted)
{
    for (const auto &app : merge_apps(load_records(true))) {
        if (app_key(app) == wanted || app.value("share_code", "") == wanted ||
            app.value("title", "") == wanted || localized(app, "title") == wanted) return app;
    }
    return nullptr;
}

bool try_lock_transaction(int &fd, bool *busy = nullptr, bool *check_failed = nullptr);
void unlock_transaction(int fd);

std::string package_status_output(int &rc)
{
    std::ostringstream out;
    int lock_fd = -1;
    bool busy = false;
    bool check_failed = false;
    const bool locked = try_lock_transaction(lock_fd, &busy, &check_failed);
    if (locked) unlock_transaction(lock_fd);
    if (check_failed) {
        emit(out, "ERROR", "package status check failed");
        rc = 1;
    } else if (!locked && busy) {
        const json pending = read_json(pending_path());
        emit(out, "PACKAGE_RUNNING", pending.value("action", ""), pending.value("package", ""));
    } else {
        emit(out, "PACKAGE_IDLE");
    }
    return out.str();
}

std::string summary_output()
{
    PackageSnapshotScope package_snapshot;
    std::ostringstream out;
    auto records = load_records(false);
    json apps = merge_apps(records);
    size_t usable = 0, cached = 0, failed = 0;
    for (const auto &record : records) {
        std::string status = record.value("status", "");
        if (status == "ok" || status == "cached") ++usable;
        if (status == "cached") ++cached;
        if (status == "error") ++failed;
    }
    std::string status = cached ? std::to_string(apps.size()) + " apps/cache" :
        std::to_string(apps.size()) + " apps/" + std::to_string(usable) + " registries";
    emit(out, "META", 1, status, free_space(), app_root().string());
    if (failed) emit(out, "WARN", "Registry unavailable");
    else if (cached) emit(out, "WARN", "Registry offline; using cached catalog");
    const json pending = read_json(pending_path());
    if (pending.is_object() && !pending.empty()) {
        int lock_fd = -1;
        bool busy = false;
        const bool locked = try_lock_transaction(lock_fd, &busy);
        if (locked) unlock_transaction(lock_fd);
        if (!locked && busy) {
            emit(out, "WARN", "Package installation still running");
            emit(out, "PACKAGE_RUNNING", pending.value("action", ""), pending.value("package", ""));
        } else {
            emit(out, "WARN", "Interrupted " + pending.value("action", std::string("package operation")) +
                 " pending; retry it from app details");
        }
    }
    std::vector<std::string> categories = {"All", "Installed"};
    for (const auto &app : apps) for (const auto &category : string_list(app.value("categories", json::array())))
        if (category != "Recommended" &&
            std::find(categories.begin(), categories.end(), category) == categories.end()) categories.push_back(category);
    for (const auto &category : categories) emit(out, "CAT", category);
    for (const auto &app : apps) {
        const std::vector<std::string> app_categories =
            string_list(app.value("categories", json::array()));
        std::ostringstream category_text;
        for (size_t index = 0; index < app_categories.size(); ++index) {
            if (index) category_text << '\x1f';
            category_text << app_categories[index];
        }
        json download = download_meta(app);
        auto state = effective_package_state(package_name(app));
        std::vector<std::string> images;
        std::string icon = app.value("_icon_local", "");
        images.push_back(icon); // Keep the icon slot even when only screenshots exist.
        for (const auto &shot : string_list(app.value("_screenshots_local", json::array()))) images.push_back(shot);
        std::ostringstream image_text;
        for (size_t i = 0; i < images.size(); ++i) { if (i) image_text << ','; image_text << images[i]; }
        std::string source;
        if (app.contains("source") && app["source"].is_object()) source = app["source"].value("repository", "");
        if (source.empty()) source = app.value("source_repo", app.value("repository", app.value("git_url", "")));
        std::string dependencies = dependencies_text(app);
        const std::string summary = localized(app, "summary");
        const std::string description = localized(app, "description");
        const std::string full_description = summary.empty() ? description :
            (description.empty() || description == summary ? summary : summary + "\n" + description);
        const json assets = app.value("assets", json::object());
        const auto screenshot_refs = string_list(assets.contains("screenshots")
            ? assets["screenshots"] : app.value("screenshots", json::array()));
        const json declared = app.value("permissions", json::object());
        uint32_t permissions = 0;
        auto permit = [&](const char *name, uint32_t bit) {
            if (declared.value(name, false)) permissions |= bit;
        };
        permit("network", 1u << 0);
        permit("microphone", 1u << 1);
        permit("camera", 1u << 2);
        permit("imu", 1u << 3);
        permit("additional_hardware", 1u << 4);
        permit("background_service", 1u << 5);
        permit("external_display", 1u << 6);
        emit(out, "APP", app_key(app), localized(app, "title"), app.value("version", ""),
             app_categories.empty() ? "Other" : app_categories.front(),
             installed(app) ? "1" : "0", (app.value("featured", false) || review(app) == "approved") ? "1" : "0",
             field(download.value("size", json("online"))), full_description,
             author(app), source, image_text.str(), dependencies, app.value("share_code", ""), app.value("_registry_name", ""),
             app.value("updated_at", app.value("published_at", "")), review(app), review(app) == "approved" ? "1" : "0", state.version,
             category_text.str(), package_name(app), screenshot_refs.size(), permissions);
    }
    return out.str();
}

std::string registries_output()
{
    std::ostringstream out;
    std::map<std::string, json> cached;
    for (const auto &record : load_records(false)) cached[record.value("url", "")] = record;
    const json config = load_config();
    for (const auto &source : config["registries"]) {
        std::string url = source.value("url", "");
        json record = cached.count(url) ? cached[url] : json::object();
        size_t count = record.value("index", json::object()).value("apps", json::array()).size();
        emit(out, "REG", url, record.value("status", "not synced"), count,
             record.value("synced_at", record.value("last_attempt_at", "")), record.value("error", ""),
             source.value("enabled", true) ? "1" : "0", source.value("name", url),
             source.value("builtin", false) ? "1" : "0", source.value("region", ""));
    }
    return out.str();
}

std::string regions_output()
{
    json config = load_config();
    std::string selected = config.value("region", "auto");
    std::string active = config.value("active_region", "default");
    std::ostringstream out;
    emit(out, "REGION", selected, selected == "auto" ? "Auto" : (active == "CN" ? "China" : "Default"),
         active == "CN" ? kCnUrl : kDefaultUrl, active);
    emit(out, "REGION_OPTION", "auto", "Auto", active == "CN" ? kCnUrl : kDefaultUrl, selected == "auto" ? "1" : "0");
    emit(out, "REGION_OPTION", "default", "Default", kDefaultUrl, selected == "default" ? "1" : "0");
    emit(out, "REGION_OPTION", "CN", "China", kCnUrl, selected == "CN" ? "1" : "0");
    return out.str();
}

void select_region(json &config, const std::string &region)
{
    config["region"] = region;
    config = normalize_config(config);
}

std::string config_output(const json &config)
{
    std::ostringstream out;
    emit(out, "CONFIG", config.value("region", "auto"), config.value("active_region", "default"), config["registries"].size());
    size_t index = 0;
    for (const auto &item : config["registries"]) {
        emit(out, "CONFIG_REG", index++, item.value("name", item.value("url", "")), item.value("url", ""),
             item.value("enabled", true) ? "1" : "0", item.value("builtin", false) ? "1" : "0", item.value("region", ""));
    }
    return out.str();
}

std::string transaction_id()
{
    std::ostringstream value;
    value << std::hex << std::chrono::steady_clock::now().time_since_epoch().count() << '-' << getpid();
    return value.str();
}

fs::path deb_path(const json &app)
{
    std::string url = download_meta(app).value("url", "");
    std::string name = fs::path(url.substr(0, url.find('?'))).filename().string();
    if (name.size() < 4 || name.substr(name.size() - 4) != ".deb") name = sha1_text(url).substr(0, 16) + ".deb";
    return cache_dir() / "downloads" / (sha1_text(url).substr(0, 16) + "-" + name);
}

std::string desktop_path(const json &app);

void emit_pending_package_job(std::ostringstream &out, const json &pending)
{
    const std::string action = pending.value("action", "");
    const std::string package = pending.value("package", "");
    const std::string tx = pending.value("transaction_id", "");
    if (pending.value("repair_requested", false)) {
        emit(out, "PACKAGE_JOB", "repair", package, "0", "", tx,
             pending_path().string());
        return;
    }
    if (action == "uninstall") {
        emit(out, "PACKAGE_JOB", "uninstall", package, "0", "", tx, pending_path().string());
        return;
    }
    const json app = pending.value("app_snapshot", json::object());
    emit(out, "PACKAGE_JOB", "install", pending.value("deb_path", ""),
         action == "reinstall" ? "1" : "0", desktop_path(app), tx,
         pending_path().string(), applaunch_exec(app),
         "/usr/lib/" + package + "/" + package + "_zero_device",
         "/usr/bin/" + package, "/usr/lib/" + package + "/" + package);
}

std::string desktop_path(const json &app)
{
    if (app.contains("app") && app["app"].is_object() && app["app"].contains("applaunch") && app["app"]["applaunch"].is_object()) {
        std::string entry = app["app"]["applaunch"].value("desktop_entry", "");
        if (!entry.empty()) return (app_root() / entry).string();
    }
    std::string slug = app.value("share_code", localized(app, "title"));
    std::transform(slug.begin(), slug.end(), slug.begin(), [](unsigned char ch) { return std::isspace(ch) ? '-' : std::tolower(ch); });
    return (app_root() / "applications" / (slug + ".desktop")).string();
}

std::string deb_field(const fs::path &path, const std::string &name)
{
    auto result = capture({"dpkg-deb", "-f", path.string(), name}, 8192);
    if (result.first != 0) throw std::runtime_error("unable to inspect deb package");
    while (!result.second.empty() && std::isspace(static_cast<unsigned char>(result.second.back()))) result.second.pop_back();
    return result.second;
}

// Raised when another package transaction holds the lock.  It carries the
// pending record so callers can tell the UI what is still running instead of
// reporting a generic failure.
class TransactionBusy : public std::runtime_error {
public:
    TransactionBusy(const std::string &message, json pending)
        : std::runtime_error(message), pending_(std::move(pending))
    {
    }

    const json &pending() const { return pending_; }

private:
    json pending_;
};

void lock_transaction_at(int &fd, const fs::path &lock)
{
    fs::create_directories(lock.parent_path());
    fd = ::open(lock.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0) throw std::runtime_error("unable to open package transaction lock");
    const int timeout_seconds = std::max(1, std::atoi(env_or("M5APPSTORE_LOCK_TIMEOUT", "30").c_str()));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    while (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            close(fd); fd = -1;
            throw std::runtime_error("unable to lock package transaction");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // The pending file lives beside the lock in every invocation mode
            // (the privileged helper locks the Store transaction directory).
            const json pending = read_json(lock.parent_path() / "pending-package.json");
            close(fd); fd = -1;
            throw TransactionBusy(
                "package transaction is still busy; retry after the package manager exits",
                pending);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void lock_transaction(int &fd)
{
    ensure_dirs();
    lock_transaction_at(fd, state_dir() / "package-transaction.lock");
}

// Best-effort variant for reconciliation: never block the UI behind a helper
// that is still installing packages in the background.
bool try_lock_transaction(int &fd, bool *busy, bool *check_failed)
{
    if (busy) *busy = false;
    if (check_failed) *check_failed = false;
    ensure_dirs();
    const fs::path lock = state_dir() / "package-transaction.lock";
    fd = ::open(lock.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0) {
        if (check_failed) *check_failed = true;
        return false;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true;
    const int error = errno;
    close(fd);
    fd = -1;
    if (busy && (error == EWOULDBLOCK || error == EAGAIN)) *busy = true;
    else if (check_failed) *check_failed = true;
    return false;
}

void unlock_transaction(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }

std::string plan_output(const std::string &id, int &rc)
{
    std::ostringstream out;
    json app = find_app(id);
    if (!app.is_object()) { emit(out, "ERROR", "app not found", id); rc = 1; return out.str(); }
    json download = download_meta(app);
    std::vector<std::string> missing;
    if (review(app) != "approved") missing.push_back("review-approved");
    std::string url = download.value("url", "");
    if (url.empty()) missing.push_back("package");
    else {
        if (!is_https_url(url)) missing.push_back("https-url");
        if (download.value("type", "") != "deb" &&
            (url.size() < 4 || url.substr(url.size() - 4) != ".deb"))
            missing.push_back("deb-only");
    }
    try {
        if (!package_digest_from_download(download).any()) missing.push_back("package-hash");
    } catch (const std::exception &) {
        missing.push_back("package-hash");
    }
    if (package_name(app).empty()) missing.push_back("package-name");
    if (access(app_root().c_str(), W_OK) != 0) missing.push_back("root-write");
    std::string missing_text;
    for (const auto &item : missing) { if (!missing_text.empty()) missing_text += ','; missing_text += item; }
    std::string deps = dependencies_text(app);
    emit(out, "PLAN", app_key(app), localized(app, "title"), app.value("version", ""),
         field(download.value("size", json("deb"))), free_space(), deps, missing_text);
    rc = (missing.empty() || (missing.size() == 1 && missing[0] == "root-write")) ? 0 : 1;
    return out.str();
}

void reconcile_pending(bool defer_report_flush);

std::string repair_package_transaction(const std::string &id, int &rc)
{
    std::ostringstream out;
    int fd = -1;
    try {
        reconcile_pending(false);
        lock_transaction(fd);
        json pending = read_json(pending_path());
        if (!pending.is_object() || pending.empty()) {
            emit(out, "PACKAGE_REPAIRED", id, "No pending transaction remained");
            emit(out, "PACKAGE_RESULT", "repair", id, "", "");
            rc = 0;
        } else if (pending.value("app_id", "") != id) {
            throw std::runtime_error("pending package transaction belongs to another app");
        } else if (package_state_unchanged(
                       pending, package_state(pending.value("package", ""))) &&
                   !pending.value("repair_scripts_quarantined", false)) {
            std::error_code error;
            if (!fs::remove(pending_path(), error) && error)
                throw std::runtime_error("unable to remove the invalid package transaction: " +
                                         error.message());
            emit(out, "PACKAGE_REPAIRED", id, "Invalid pending transaction removed");
            emit(out, "PACKAGE_RESULT", "repair", id,
                 pending.value("package", ""), "");
            rc = 0;
        } else {
            pending["helper_completed"] = false;
            pending["helper_started"] = false;
            pending["repair_requested"] = true;
            pending["repair_requested_at"] = now_text();
            pending["repair_attempts"] = pending.value("repair_attempts", 0) + 1;
            pending["recovery_reason"] = "Repairing interrupted Debian package state";
            pending.erase("helper_failed");
            pending.erase("helper_exit_code");
            pending.erase("helper_failed_at");
            pending.erase("repair_completed");
            pending.erase("repair_completed_at");
            pending.erase("repair_outcome");
            pending.erase("repair_detail");
            write_json(pending_path(), pending);
            emit(out, "PACKAGE_REPAIR_READY", id,
                 pending.value("package", ""), pending.value("repair_attempts", 1));
            rc = 0;
        }
    } catch (const std::exception &error) {
        emit(out, "ERROR", error.what(), 1);
        rc = 1;
    }
    unlock_transaction(fd);
    return out.str();
}

std::string prepare_package(const std::string &action, const std::string &id, int &rc)
{
    std::ostringstream out;
    int fd = -1;
    try {
        lock_transaction(fd);
        clear_package_cancel_marker(pending_path().string());
        g_package_cancel = false;
        json pending = read_json(pending_path());
        if (pending.is_object() && pending.value("repair_requested", false) &&
            pending.value("app_id", "") == id && pending.value("action", "") == action) {
            emit_pending_package_job(out, pending);
            rc = 0;
            unlock_transaction(fd);
            return out.str();
        }
        json app = find_app(id);
        if (!app.is_object()) throw std::runtime_error("app not found: " + id);
        if (pending.is_object() && !pending.empty()) {
            const bool same_operation = pending.value("app_id", "") == app_key(app) &&
                pending.value("action", "") == action;
            if (!same_operation && package_state_unchanged(
                    pending, package_state(pending.value("package", "")))) {
                fs::remove(pending_path());
                pending = json::object();
            } else if (!same_operation) {
                emit(out, "PENDING_CONFLICT", pending.value("app_id", ""),
                     pending.value("action", ""), pending.value("package", ""));
                throw std::runtime_error("another package transaction is pending; finish or retry its original operation");
            }
        }
        if (pending.is_object() && !pending.empty()) {
            if (pending.value("helper_completed", false))
                throw std::runtime_error("package operation was applied but not finalized; refresh Store to recover it");
            if (action != "uninstall") {
                const fs::path saved_deb = pending.value("deb_path", "");
                const json download = download_meta(app);
                PackageDigest digest = package_digest_from_pending(pending);
                if (!digest.any()) digest = package_digest_from_download(download);
                if (!digest.any())
                    throw std::runtime_error("pending package download has no expected hash");
                const auto apply_digest = [&]() {
                    if (!digest.sha256.empty()) pending["expected_sha256"] = digest.sha256;
                    else pending.erase("expected_sha256");
                    if (!digest.md5.empty()) pending["expected_md5"] = digest.md5;
                    else pending.erase("expected_md5");
                };
                if (saved_deb.empty() || !fs::is_regular_file(saved_deb) ||
                    !package_matches_digest(saved_deb, digest)) {
                    const std::string url = download.value("url", "");
                    if (url.empty())
                        throw std::runtime_error("pending package download cannot be recovered from registry metadata");
                    const fs::path destination = deb_path(app);
                    fs::path partial = destination.string() + ".parted";
                    emit(out, "PROGRESS", "download", 0, 0, -1,
                         "Recovering package download");
                    curl_download(url, partial, true, &g_package_cancel);
                    if (!package_matches_digest(partial, digest)) {
                        fs::remove(partial);
                        throw std::runtime_error("recovered package " +
                                                 package_digest_name(digest) + " mismatch");
                    }
                    fs::rename(partial, destination);
                    if (deb_field(destination, "Package") != pending.value("package", ""))
                        throw std::runtime_error("recovered Debian package name does not match transaction");
                    pending["deb_path"] = destination.string();
                    apply_digest();
                    pending["expected_package_version"] = deb_field(destination, "Version");
                    write_json(pending_path(), pending);
                } else {
                    const std::string stored_sha256 = normalize_hex_digest(
                        field(pending.value("expected_sha256", "")));
                    const std::string stored_md5 = normalize_hex_digest(
                        field(pending.value("expected_md5", "")));
                    if (stored_sha256 != digest.sha256 || stored_md5 != digest.md5) {
                        apply_digest();
                        write_json(pending_path(), pending);
                    }
                }
            }
            emit_pending_package_job(out, pending);
            rc = 0;
            unlock_transaction(fd);
            return out.str();
        }
        std::string package = package_name(app);
        if (package.empty()) throw std::runtime_error("deb package name missing");
        const auto previous_state = package_state(package);
        if (!previous_state.known)
            throw std::runtime_error("unable to determine current Debian package state");
        if ((action == "uninstall" || action == "reinstall" || action == "upgrade") &&
            !previous_state.installed)
            throw std::runtime_error("package is not currently installed");
        if (action == "install" && previous_state.installed)
            throw std::runtime_error("package is already installed; use reinstall or upgrade");
        std::string tx = transaction_id();
        pending = {{"schema_version", 2}, {"transaction_id", tx}, {"action", action},
                   {"app_id", app_key(app)}, {"package", package}, {"created_at", now_text()},
                   {"helper_completed", false}, {"previously_installed", previous_state.installed},
                   {"previous_version", previous_state.version}, {"expected_version", app.value("version", "")},
                   {"app_snapshot", app}};
        if (previous_state.installed) {
            const json records = installed_records();
            const json record = records.value(app_key(app), json::object());
            const fs::path rollback_deb = record.value("deb_path", "");
            if (!rollback_deb.empty() && fs::is_regular_file(rollback_deb)) {
                try {
                    if (deb_field(rollback_deb, "Package") == package &&
                        deb_field(rollback_deb, "Version") == previous_state.version)
                        pending["rollback_deb_path"] = rollback_deb.string();
                } catch (...) {
                    // A stale cached package must not prevent a new transaction.
                }
            }
        }
        if (action == "uninstall") {
            write_json(pending_path(), pending);
            emit_pending_package_job(out, pending);
        } else {
            if (action != "install" && action != "reinstall" && action != "upgrade") throw std::runtime_error("unsupported package action");
            if (review(app) != "approved") throw std::runtime_error("only approved apps can be installed");
            json download = download_meta(app);
            const std::string url = download.value("url", "");
            if (url.empty()) throw std::runtime_error("package download URL is missing");
            if (!is_https_url(url))
                throw std::runtime_error("refusing non-HTTPS package URL: " + url);
            const PackageDigest digest = package_digest_from_download(download);
            if (!digest.any()) throw std::runtime_error("package download hash is missing");
            fs::path destination = deb_path(app);
            if (!fs::exists(destination) || !package_matches_digest(destination, digest)) {
                fs::path partial = destination.string() + ".parted";
                emit(out, "PROGRESS", "download", 0, 0, -1, "Downloading package");
                curl_download(url, partial, true, &g_package_cancel);
                if (g_package_cancel) throw std::runtime_error("package operation cancelled");
                if (!package_matches_digest(partial, digest)) {
                    fs::remove(partial);
                    throw std::runtime_error("package " + package_digest_name(digest) + " mismatch");
                }
                fs::rename(partial, destination);
            }
            if (deb_field(destination, "Package") != package) throw std::runtime_error("downloaded deb package name does not match registry metadata");
            pending["deb_path"] = destination.string();
            if (!digest.sha256.empty()) pending["expected_sha256"] = digest.sha256;
            else pending.erase("expected_sha256");
            if (!digest.md5.empty()) pending["expected_md5"] = digest.md5;
            else pending.erase("expected_md5");
            pending["expected_package_version"] = deb_field(destination, "Version");
            write_json(pending_path(), pending);
            emit_pending_package_job(out, pending);
        }
        rc = 0;
    } catch (const TransactionBusy &busy) {
        const json &pending = busy.pending();
        emit(out, "PENDING_BUSY",
             pending.is_object() ? pending.value("app_id", "") : "",
             pending.is_object() ? pending.value("action", "") : "",
             pending.is_object() ? pending.value("package", "") : "");
        emit(out, "ERROR", busy.what(), 1);
        rc = 1;
    } catch (const std::exception &error) { emit(out, "ERROR", error.what(), 1); rc = 1; }
    unlock_transaction(fd);
    return out.str();
}

void rewrite_desktop(const fs::path &path, const std::vector<std::string> &candidates)
{
    if (!fs::exists(path)) return;
    const fs::path resolved = fs::canonical(path);
    const fs::path allowed = fs::weakly_canonical(app_root() / "applications");
    if (resolved.parent_path() != allowed || resolved.extension() != ".desktop")
        throw std::runtime_error("desktop entry is outside the APPLaunch applications directory");
    std::string executable;
    for (const auto &candidate : candidates) {
        std::string command = candidate.substr(0, candidate.find(' '));
        if (!command.empty() && fs::is_regular_file(command) && access(command.c_str(), X_OK) == 0) { executable = command; break; }
    }
    if (executable.empty()) return;
    std::ifstream input(path);
    std::vector<std::string> lines;
    std::string line;
    bool replaced = false;
    while (std::getline(input, line)) {
        if (line.rfind("Exec=", 0) == 0) { line = "Exec=" + executable; replaced = true; }
        lines.push_back(line);
    }
    if (!replaced) lines.push_back("Exec=" + executable);
    std::ofstream output(path, std::ios::trunc);
    for (const auto &item : lines) output << item << '\n';
}

bool valid_debian_package_name(const std::string &package)
{
    if (package.empty() || package.size() > 255 ||
        !std::isalnum(static_cast<unsigned char>(package.front()))) return false;
    return std::all_of(package.begin(), package.end(), [](unsigned char ch) {
        return std::islower(ch) || std::isdigit(ch) || ch == '+' || ch == '-' || ch == '.';
    });
}

bool report_package_from_snapshot(const json &app, const std::string &transaction_package,
                                  std::string &package)
{
    if (!app.is_object()) return false;
    const auto download = app.find("download");
    if (download == app.end() || !download->is_object()) return false;
    const auto package_field = download->find("package");
    if (package_field == download->end() || !package_field->is_string()) return false;
    const std::string snapshot_package = package_field->get<std::string>();
    if (snapshot_package != transaction_package ||
        !install_report::valid_debian_package_name(snapshot_package))
        return false;
    package = snapshot_package;
    return true;
}

bool report_uuid_from_snapshot(const json &app, std::string &uuid)
{
    uuid.clear();
    if (!app.is_object()) return false;
    const auto field_it = app.find("uuid");
    if (field_it == app.end() || !field_it->is_string()) return false;
    return install_report::normalize_app_uuid(field_it->get<std::string>(), uuid);
}

struct PendingInstallCandidate {
    std::string action;
    std::string app_id;
    std::string transaction_id;
    std::string package;
    std::string expected_version;
};

bool parse_pending_install_candidate(const json &pending,
                                     const std::string &pending_file,
                                     PendingInstallCandidate &candidate)
{
    try {
        if (!pending.is_object() || pending.empty()) return false;
        const auto helper_it = pending.find("helper_completed");
        if (helper_it == pending.end() || !helper_it->is_boolean() ||
            !helper_it->get<bool>())
            return false;
        const auto action_it = pending.find("action");
        if (action_it == pending.end() || !action_it->is_string()) return false;
        const std::string action = action_it->get<std::string>();
        if (action != "install" && action != "reinstall" && action != "upgrade")
            return false;
        const auto app_id_it = pending.find("app_id");
        if (app_id_it == pending.end() || !app_id_it->is_string()) return false;
        const std::string app_id = app_id_it->get<std::string>();
        if (app_id.empty()) return false;
        const auto tx_it = pending.find("transaction_id");
        if (tx_it == pending.end() || !tx_it->is_string()) return false;
        const std::string transaction_id = tx_it->get<std::string>();
        if (transaction_id.empty()) return false;
        const auto package_it = pending.find("package");
        if (package_it == pending.end() || !package_it->is_string()) return false;
        const std::string package = package_it->get<std::string>();
        if (!valid_debian_package_name(package)) return false;
        const auto expected_it = pending.find("expected_package_version");
        if (expected_it == pending.end() || !expected_it->is_string()) return false;
        const std::string expected_version = expected_it->get<std::string>();
        if (expected_version.empty()) return false;
        if (const auto deb_it = pending.find("deb_path");
            deb_it != pending.end() && !deb_it->is_string())
            return false;
        const auto false_flag = [&](const char *name) {
            const auto it = pending.find(name);
            return it == pending.end() || (it->is_boolean() && !it->get<bool>());
        };
        if (!false_flag("helper_failed") || !false_flag("helper_timed_out") ||
            !false_flag("repair_failed"))
            return false;
        bool repair_requested = false;
        bool repair_completed = false;
        std::string repair_outcome;
        bool has_repair_outcome = false;
        const auto requested_it = pending.find("repair_requested");
        if (requested_it != pending.end()) {
            if (!requested_it->is_boolean()) return false;
            repair_requested = requested_it->get<bool>();
        }
        const auto completed_it = pending.find("repair_completed");
        if (completed_it != pending.end()) {
            if (!completed_it->is_boolean()) return false;
            repair_completed = completed_it->get<bool>();
        }
        const auto outcome_it = pending.find("repair_outcome");
        if (outcome_it != pending.end()) {
            if (!outcome_it->is_string()) return false;
            has_repair_outcome = true;
            repair_outcome = outcome_it->get<std::string>();
        }
        if (repair_requested || repair_completed || has_repair_outcome) {
            if (!repair_completed || repair_outcome != "completed") return false;
        }
        const auto snapshot_it = pending.find("app_snapshot");
        if (snapshot_it == pending.end() || !snapshot_it->is_object()) return false;
        std::string snapshot_package;
        if (!report_package_from_snapshot(*snapshot_it, package, snapshot_package))
            return false;
        if (app_key(*snapshot_it).empty()) return false;
        if (package_cancel_requested(pending_file, transaction_id)) return false;
        candidate = {action, app_id, transaction_id, package, expected_version};
        return true;
    } catch (...) {
        return false;
    }
}

bool package_reached_original_target(const json &pending, const PackageState &state)
{
    if (!state.known) return false;
    if (pending.value("action", "") == "uninstall") return !state.installed;
    const std::string expected = pending.value("expected_package_version", "");
    return state.installed && !expected.empty() && state.version == expected;
}

fs::path repair_backup_dir(const json &pending)
{
    const fs::path root = expand_home(env_or(
        "M5APPSTORE_REPAIR_BACKUP_DIR", "/var/backups/cardputerzero-appstore"));
    return root / sha1_text(pending.value("transaction_id", "invalid-transaction"));
}

fs::path dpkg_info_dir()
{
    return expand_home(env_or("M5APPSTORE_DPKG_INFO_DIR", "/var/lib/dpkg/info"));
}

bool maintainer_script_name(const std::string &filename, const std::string &package)
{
    const size_t dot = filename.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string owner = filename.substr(0, dot);
    if (owner != package && owner.rfind(package + ":", 0) != 0) return false;
    static const std::set<std::string> scripts = {
        "preinst", "postinst", "prerm", "postrm", "config"
    };
    return scripts.count(filename.substr(dot + 1)) != 0;
}

void quarantine_maintainer_scripts(json &pending, const fs::path &pending_file)
{
    const std::string package = pending.value("package", "");
    if (!valid_debian_package_name(package))
        throw std::runtime_error("invalid Debian package name in repair transaction");
    const fs::path info = dpkg_info_dir();
    const fs::path backup = repair_backup_dir(pending);
    fs::create_directories(backup);
    ::chmod(backup.c_str(), 0700);
    pending["repair_scripts_quarantined"] = true;
    pending["repair_script_backup"] = backup.string();
    pending["repair_quarantined_files"] = json::array();
    write_json(pending_file, pending);
    std::error_code error;
    if (!fs::is_directory(info, error))
        throw std::runtime_error("Debian maintainer-script directory is unavailable");
    for (const auto &entry : fs::directory_iterator(info)) {
        const std::string filename = entry.path().filename().string();
        if (!maintainer_script_name(filename, package)) continue;
        const fs::path destination = backup / filename;
        if (!fs::exists(destination)) fs::rename(entry.path(), destination);
        pending["repair_quarantined_files"].push_back(filename);
        write_json(pending_file, pending);
    }
}

void restore_quarantined_scripts(json &pending, const fs::path &pending_file)
{
    const fs::path backup = repair_backup_dir(pending);
    const fs::path info = dpkg_info_dir();
    std::error_code error;
    if (fs::is_directory(backup, error)) {
        for (const auto &entry : fs::directory_iterator(backup)) {
            const fs::path destination = info / entry.path().filename();
            if (!fs::exists(destination)) fs::rename(entry.path(), destination);
        }
        fs::remove(backup, error);
    }
    pending["repair_scripts_quarantined"] = false;
    pending.erase("repair_script_backup");
    pending.erase("repair_quarantined_files");
    write_json(pending_file, pending);
}

void discard_quarantined_scripts(json &pending)
{
    std::error_code ignored;
    fs::remove_all(repair_backup_dir(pending), ignored);
    pending["repair_scripts_quarantined"] = false;
    pending.erase("repair_script_backup");
    pending.erase("repair_quarantined_files");
}

void settle_package_triggers(json &pending,
                              const std::function<bool()> &cancel_requested = {})
{
    std::printf("PROGRESS\trepair-triggers\t0\t0\t-1\tFinishing package triggers\n");
    std::fflush(stdout);
    const int result = run_bounded(
        {"dpkg", "--triggers-only", "--pending"},
        bounded_seconds("M5APPSTORE_REPAIR_TRIGGER_TIMEOUT", 60, 300),
        cancel_requested);
    if (result == package_stream::kCancelledExitCode)
        throw std::runtime_error("package operation cancelled");
    pending["repair_trigger_exit_code"] = result;
    if (result != 0)
        pending["repair_warning"] = "Package triggers remain pending";
    else
        pending.erase("repair_warning");
}

int finish_repair(json &pending, const fs::path &pending_file,
                  const std::string &outcome, const std::string &detail,
                  const std::function<bool()> &cancel_requested = {})
{
    settle_package_triggers(pending, cancel_requested);
    pending["repair_completed"] = true;
    pending["repair_completed_at"] = now_text();
    pending["repair_outcome"] = outcome;
    pending["repair_detail"] = detail;
    pending["helper_completed"] = true;
    pending["helper_completed_at"] = now_text();
    pending.erase("repair_failed");
    pending.erase("repair_failed_at");
    write_json(pending_file, pending);
    std::printf("PACKAGE_HELPER\trepair\t%s\n", pending.value("package", "").c_str());
    return 0;
}

int repair_package_state(json &pending, const fs::path &pending_file,
                         const std::function<bool()> &cancel_requested = {})
{
    const std::string package = pending.value("package", "");
    if (!valid_debian_package_name(package))
        throw std::runtime_error("invalid Debian package name in repair transaction");
    auto run_step = [&](const std::vector<std::string> &args, int timeout_seconds) {
        const int result = run_bounded(args, timeout_seconds, cancel_requested);
        if (result == package_stream::kCancelledExitCode)
            throw std::runtime_error("package operation cancelled");
        return result;
    };

    PackageState state = package_state(package);
    if (package_reached_original_target(pending, state)) {
        discard_quarantined_scripts(pending);
        return finish_repair(pending, pending_file, "completed",
                             "Interrupted package operation had already completed",
                             cancel_requested);
    }

    const bool install_like = pending.value("action", "") != "uninstall";
    const std::string previous_version = pending.value("previous_version", "");
    if (install_like && pending.value("previously_installed", false) && state.known &&
        state.installed && !previous_version.empty() && state.version == previous_version) {
        // A reboot can happen after dpkg restored the old version but before the
        // transaction JSON was checkpointed.  Recognize that rollback instead
        // of attempting to remove a known-good package on the next run.
        discard_quarantined_scripts(pending);
        return finish_repair(pending, pending_file, "restored",
                             "Previous package version was already restored",
                             cancel_requested);
    }
    if (install_like && state.known && !state.installed) {
        discard_quarantined_scripts(pending);
        return finish_repair(pending, pending_file, "rolled_back",
                             "Broken package was already absent; transaction rolled back",
                             cancel_requested);
    }
    if (install_like && !pending.value("repair_scripts_quarantined", false)) {
        std::printf("PROGRESS\trepair-configure\t0\t0\t-1\tConfiguring interrupted package\n");
        std::fflush(stdout);
        const int configure_result = run_step(
            {"dpkg", "--configure", package},
            bounded_seconds("M5APPSTORE_REPAIR_CONFIGURE_TIMEOUT", 120, 600));
        pending["repair_configure_exit_code"] = configure_result;
        write_json(pending_file, pending);
        state = package_state(package);
        if (package_reached_original_target(pending, state)) {
            discard_quarantined_scripts(pending);
            return finish_repair(pending, pending_file, "completed",
                                 "Interrupted package was configured successfully",
                                 cancel_requested);
        }
    }

    if (install_like && pending.value("previously_installed", false) &&
        !pending.value("repair_scripts_quarantined", false)) {
        const fs::path rollback_deb = pending.value("rollback_deb_path", "");
        bool rollback_valid = !rollback_deb.empty() && fs::is_regular_file(rollback_deb);
        if (rollback_valid) {
            try {
                rollback_valid = deb_field(rollback_deb, "Package") == package &&
                    !previous_version.empty() &&
                    deb_field(rollback_deb, "Version") == previous_version;
            } catch (...) {
                rollback_valid = false;
            }
        }
        if (rollback_valid) {
            std::printf("PROGRESS\trepair-restore\t0\t0\t-1\tRestoring previous package version\n");
            std::fflush(stdout);
            const int restore_result = run_step(
                {"dpkg", "--install", rollback_deb.string()},
                bounded_seconds("M5APPSTORE_REPAIR_RESTORE_TIMEOUT", 120, 600));
            pending["repair_restore_exit_code"] = restore_result;
            write_json(pending_file, pending);
            state = package_state(package);
            if (state.known && state.installed && state.version == previous_version) {
                discard_quarantined_scripts(pending);
                return finish_repair(pending, pending_file, "restored",
                                     "Previous package version was restored",
                                     cancel_requested);
            }
        }
    }

    std::printf("PROGRESS\trepair-rollback\t0\t0\t-1\tRolling back broken package\n");
    std::fflush(stdout);
    int remove_result = run_step(
        {"dpkg", "--force-remove-reinstreq", "--remove", package},
        bounded_seconds("M5APPSTORE_REPAIR_REMOVE_TIMEOUT", 60, 300));
    pending["repair_remove_exit_code"] = remove_result;
    write_json(pending_file, pending);
    state = package_state(package);
    if (state.known && !state.installed) {
        discard_quarantined_scripts(pending);
        return finish_repair(pending, pending_file,
                             pending.value("action", "") == "uninstall" ? "completed" : "rolled_back",
                             "Broken package was removed and the transaction was rolled back",
                             cancel_requested);
    }

    std::printf("PROGRESS\trepair-force-remove\t0\t0\t-1\tIsolating broken package scripts\n");
    std::fflush(stdout);
    quarantine_maintainer_scripts(pending, pending_file);
    try {
        remove_result = run_step(
            {"dpkg", "--force-all", "--remove", package},
            bounded_seconds("M5APPSTORE_REPAIR_FORCE_TIMEOUT", 60, 300));
    } catch (...) {
        PackageState current{};
        try { current = package_state(package); } catch (...) {}
        if (current.known && !current.installed)
            discard_quarantined_scripts(pending);
        else
            restore_quarantined_scripts(pending, pending_file);
        write_json(pending_file, pending);
        throw;
    }
    pending["repair_force_remove_exit_code"] = remove_result;
    write_json(pending_file, pending);
    state = package_state(package);
    if (state.known && !state.installed) {
        discard_quarantined_scripts(pending);
        return finish_repair(pending, pending_file,
                             pending.value("action", "") == "uninstall" ? "completed" : "rolled_back",
                             "Broken maintainer scripts were isolated and the package was removed",
                             cancel_requested);
    }

    restore_quarantined_scripts(pending, pending_file);
    pending["repair_failed"] = true;
    pending["repair_failed_at"] = now_text();
    pending["repair_detail"] = "Unable to configure or remove the affected package";
    write_json(pending_file, pending);
    std::fprintf(stderr, "REPAIR_FAILED\t%s\tUnable to configure or remove package\n",
                 package.c_str());
    return remove_result == 0 ? 1 : remove_result;
}

constexpr int kUserTimerWakeTimeoutMs = 200;

struct UserTimerWakePlan {
    uid_t uid = 0;
    gid_t gid = 0;
    std::string program;
    std::vector<std::string> argv;
    std::vector<std::string> envp;
};

bool build_user_timer_wake_plan(const fs::path &pending_file, const json &pending,
                                UserTimerWakePlan &plan)
{
    if (geteuid() != 0) return false;
    const char *sudo_uid = std::getenv("SUDO_UID");
    if (!sudo_uid || std::string(sudo_uid) != "1000") return false;
    const char *state_override = std::getenv("M5APPSTORE_STATE_DIR");
    if (state_override && state_override[0]) return false;
    // The privileged helper is only allowed to wake the standard device's
    // user timer.  Never let report configuration or test seams enter this
    // path; custom/test configuration keeps the existing next-start recovery.
    for (const char *name : {"M5APPSTORE_INSTALL_REPORT_URL",
                             "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE",
                             "M5APPSTORE_INSTALL_REPORT_TIMEOUT",
                             "M5APPSTORE_INSTALL_REPORT_SERIAL_FILE",
                             "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL"}) {
        if (std::getenv(name) != nullptr) return false;
    }
    const passwd *user = getpwuid(1000);
    if (!user || user->pw_uid != 1000 || !user->pw_name || !user->pw_name[0] ||
        !user->pw_dir || user->pw_dir[0] != '/')
        return false;
    if (const char *sudo_user = std::getenv("SUDO_USER");
        sudo_user && sudo_user[0] && std::string(sudo_user) != user->pw_name)
        return false;
    const fs::path default_pending = fs::path(user->pw_dir) /
        ".local/share/cardputerzero-appstore/pending-package.json";
    if (pending_file.empty() || pending_file.is_relative()) return false;
    std::error_code ec;
    const fs::path resolved_pending = fs::weakly_canonical(pending_file, ec);
    if (ec) return false;
    const fs::path resolved_default = fs::weakly_canonical(default_pending, ec);
    if (ec || resolved_pending != resolved_default) return false;
    struct stat info {};
    if (::lstat(pending_file.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
        return false;
    PendingInstallCandidate candidate;
    if (!parse_pending_install_candidate(pending, pending_file.string(), candidate))
        return false;
    plan.uid = user->pw_uid;
    plan.gid = user->pw_gid;
    plan.program = "/usr/bin/systemctl";
    plan.argv = {"--user", "--no-block", "restart", "appstore.timer"};
    const std::string runtime_dir = "/run/user/1000";
    plan.envp = {
        "HOME=" + std::string(user->pw_dir),
        "USER=" + std::string(user->pw_name),
        "LOGNAME=" + std::string(user->pw_name),
        "XDG_RUNTIME_DIR=" + runtime_dir,
        "DBUS_SESSION_BUS_ADDRESS=unix:path=" + runtime_dir + "/bus",
    };
    return true;
}

bool send_user_timer_wake(const UserTimerWakePlan &plan)
{
    std::vector<std::string> arguments;
    arguments.reserve(plan.argv.size() + 1);
    arguments.push_back(plan.program);
    arguments.insert(arguments.end(), plan.argv.begin(), plan.argv.end());
    std::vector<char *> argv;
    argv.reserve(arguments.size() + 1);
    for (auto &item : arguments) argv.push_back(const_cast<char *>(item.c_str()));
    argv.push_back(nullptr);
    std::vector<char *> envp;
    envp.reserve(plan.envp.size() + 1);
    for (const auto &item : plan.envp) envp.push_back(const_cast<char *>(item.c_str()));
    envp.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        package_stream::reset_child_signals();
        if (::setgroups(0, nullptr) != 0) ::_exit(126);
        if (::setresgid(plan.gid, plan.gid, plan.gid) != 0) ::_exit(126);
        if (::setresuid(plan.uid, plan.uid, plan.uid) != 0) ::_exit(126);
        if (::geteuid() != plan.uid || ::getuid() != plan.uid ||
            ::getegid() != plan.gid || ::getgid() != plan.gid)
            ::_exit(126);
        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull < 0) ::_exit(126);
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
        if (devnull > STDERR_FILENO) ::close(devnull);
        for (int fd = 3; fd < 1024; ++fd) ::close(fd);
        ::execve(plan.program.c_str(), argv.data(), envp.data());
        ::_exit(127);
    }
    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kUserTimerWakeTimeoutMs);
    for (;;) {
        const pid_t waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == pid) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (waited < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

void notify_user_timer_after_helper_success(const fs::path &pending_file,
                                            const json &pending)
{
    try {
        UserTimerWakePlan plan;
        if (!build_user_timer_wake_plan(pending_file, pending, plan)) return;
        (void)send_user_timer_wake(plan);
    } catch (...) {
    }
}

int package_helper(const std::string &action, const std::string &value, bool reinstall,
                   bool force_overwrite,
                   const std::string &desktop, const std::vector<std::string> &execs,
                   const std::string &transaction, const std::string &pending_file)
{
    int fd = -1;
    fs::path path = pending_file.empty() ? pending_path() : fs::path(pending_file);
    bool transaction_validated = false;
    bool repairing = false;
    bool cancel_seen = false;
    auto last_cancel_check = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    auto cancel_requested = [&]() {
        if (cancel_seen) return true;
        const auto now = std::chrono::steady_clock::now();
        if (now - last_cancel_check < std::chrono::milliseconds(500)) return false;
        last_cancel_check = now;
        cancel_seen = package_cancel_requested(path.string(), transaction);
        return cancel_seen;
    };
    try {
        if (geteuid() != 0) throw std::runtime_error("package helper requires root");
        if (fs::weakly_canonical(path) != fs::weakly_canonical(privileged_pending_path()))
            throw std::runtime_error("package pending path is not the Store transaction file");
        // The privileged helper may have HOME=/root.  Lock beside the validated
        // pending file so it serializes with the unprivileged Store process.
        lock_transaction_at(fd, path.parent_path() / "package-transaction.lock");
        json pending = read_json(path);
        if (!pending.is_object() || pending.value("transaction_id", "") != transaction)
            throw std::runtime_error("package transaction does not match helper request");
        transaction_validated = true;
        repairing = pending.value("repair_requested", false);
        const std::string pending_action = pending.value("action", "");
        const std::string expected_helper_action = repairing ? "repair" :
            (pending_action == "uninstall" ? "uninstall" : "install");
        const std::string expected_value = repairing ? pending.value("package", "") :
            (pending_action == "uninstall" ? pending.value("package", "") :
                                              pending.value("deb_path", ""));
        const bool expected_reinstall = !repairing && pending_action == "reinstall";
        if (action != expected_helper_action || value != expected_value ||
            reinstall != expected_reinstall)
            throw std::runtime_error("package helper arguments do not match the pending transaction");
        if (pending.value("helper_completed", false))
            throw std::runtime_error("package helper transaction is already complete");
        pending["helper_started"] = true;
        pending["helper_started_at"] = now_text();
        pending.erase("helper_failed");
        pending.erase("helper_exit_code");
        pending.erase("helper_failed_at");
        pending.erase("helper_timed_out");
        write_json(path, pending);
        if (repairing) {
            const int result = repair_package_state(pending, path, cancel_requested);
            if (result != 0)
                throw std::runtime_error("package repair failed with exit code " +
                                         std::to_string(result));
            unlock_transaction(fd);
            fd = -1;
            notify_user_timer_after_helper_success(path, pending);
            return 0;
        }
        std::vector<std::string> command;
        if (action == "install") {
            std::printf("PROGRESS\tverify\t0\t0\t-1\tVerifying package\n");
            std::fflush(stdout);
            if (!fs::is_regular_file(value))
                throw std::runtime_error("prepared Debian package is missing");
            PackageDigest expected = package_digest_from_pending(pending);
            if (!expected.any()) {
                // Backward compatibility for transactions created before hashes
                // were recorded at the top level.
                expected = package_digest_from_download(
                    download_meta(pending.value("app_snapshot", json::object())));
            }
            if (!expected.any())
                throw std::runtime_error(
                    "prepared Debian package failed verification: expected hash is missing");
            if (!package_matches_digest(value, expected))
                throw std::runtime_error("prepared Debian package failed " +
                                         package_digest_name(expected) + " verification");
            if (deb_field(value, "Package") != pending.value("package", "") ||
                deb_field(value, "Version") != pending.value("expected_package_version", ""))
                throw std::runtime_error("prepared Debian package metadata changed after preparation");
            std::printf("PROGRESS\tdependencies\t0\t0\t-1\tChecking package dependencies\n");
            std::fflush(stdout);
            bool dependencies_ok = true;
            std::string dependencies;
            for (const char *field_name : {"Pre-Depends", "Depends"}) {
                auto value_result = capture({"dpkg-deb", "-f", value, field_name}, 64 * 1024);
                if (value_result.first != 0) dependencies_ok = false;
                else if (!value_result.second.empty()) { if (!dependencies.empty()) dependencies += ", "; dependencies += value_result.second; }
            }
            if (dependencies_ok && !dependencies.empty())
                dependencies_ok = capture({"dpkg-checkbuilddeps", "-d", dependencies, "/dev/null"}, 64 * 1024).first == 0;
            if (dependencies_ok) {
                command = {"dpkg"};
                if (force_overwrite) command.push_back("--force-overwrite");
                command.insert(command.end(), {"--install", value});
            }
            else {
                auto audit = capture({"dpkg", "--audit"}, 64 * 1024);
                if (audit.first != 0 || !audit.second.empty())
                    throw std::runtime_error("cannot resolve package dependencies while dpkg has unfinished packages");
                command = {"apt-get", "-y", "-o", "APT::Status-Fd=1"};
                if (force_overwrite)
                    command.insert(command.end(), {"-o", "Dpkg::Options::=--force-overwrite"});
                if (reinstall) command.push_back("--reinstall");
                command.insert(command.end(), {"install", value});
            }
        } else if (action == "uninstall") command = {"dpkg", "--remove", value};
        else throw std::runtime_error("unsupported package helper action");
        std::printf("PROGRESS\tpackage-manager\t0\t0\t-1\t%s package\n",
                    action == "install" ? "Installing" : "Removing");
        std::fflush(stdout);
        // Dependency downloads on a slow link routinely need well over the old
        // 10-minute default; a timeout must be reported as a timeout, never as
        // a plain package failure.
        const int timeout_seconds = bounded_seconds("M5APPSTORE_PACKAGE_TIMEOUT", 3600, 7200);
        std::string last_error;
        std::mutex progress_mutex;
        auto on_line = [&](const std::string &line) {
            std::lock_guard<std::mutex> lock(progress_mutex);
            const package_stream::ProgressUpdate update = package_stream::parse_progress_line(line);
            if (update.error) {
                last_error = package_stream::truncate_error_line(update.message);
                return;
            }
            if (!update.recognized) return;
            const std::string progress = package_stream::format_progress_line(update);
            std::fwrite(progress.data(), 1, progress.size(), stdout);
            std::fflush(stdout);
        };
        auto on_heartbeat = [&]() {
            std::lock_guard<std::mutex> lock(progress_mutex);
            const std::string heartbeat =
                "PROGRESS\tpackage-manager\t0\t0\t-1\tStill installing package (dependency download may be slow)\n";
            std::fwrite(heartbeat.data(), 1, heartbeat.size(), stdout);
            std::fflush(stdout);
        };
        const int result = package_stream::run_streaming_command(
            command, timeout_seconds, on_line, on_heartbeat, cancel_requested);
        if (result != 0) {
            pending["helper_failed"] = true;
            pending["helper_exit_code"] = result;
            pending["helper_failed_at"] = now_text();
            if (result == 124) pending["helper_timed_out"] = true;
            write_json(path, pending);
            if (result == 124)
                throw std::runtime_error(package_stream::timeout_failure_message(timeout_seconds));
            if (result == package_stream::kCancelledExitCode)
                throw std::runtime_error("package operation cancelled");
            throw std::runtime_error(package_stream::failure_message(result, last_error));
        }
        const PackageState resulting_state = package_state(pending.value("package", ""));
        const std::string expected_version = pending.value("expected_package_version", "");
        if (!resulting_state.known ||
            (action == "uninstall" ? resulting_state.installed
                                   : (!resulting_state.installed || expected_version.empty() ||
                                      resulting_state.version != expected_version)))
            throw std::runtime_error("package manager exited successfully but package state verification failed");
        if (action == "install" && !desktop.empty()) rewrite_desktop(desktop, execs);
        pending["helper_completed"] = true;
        pending["helper_completed_at"] = now_text();
        write_json(path, pending);
        std::printf("PACKAGE_HELPER\t%s\t%s\n", action.c_str(), value.c_str());
        unlock_transaction(fd);
        fd = -1;
        notify_user_timer_after_helper_success(path, pending);
        return 0;
    } catch (const std::exception &error) {
        if (transaction_validated) {
            try {
                json failed = read_json(path);
                if (failed.is_object() &&
                    failed.value("transaction_id", "") == transaction &&
                    !failed.value("helper_completed", false)) {
                    const PackageState state = package_state(failed.value("package", ""));
                    // A timeout is not "state unchanged, forget it": keep the
                    // pending record (helper_timed_out/helper_exit_code) so the
                    // interrupted operation can be diagnosed and retried, but do
                    // not offer a repair the package does not need.
                    const bool timed_out = failed.value("helper_timed_out", false);
                    if (timed_out) {
                        failed["helper_failed"] = false;
                        failed["helper_started"] = false;
                        write_json(path, failed);
                        std::fprintf(stderr,
                                     "WARNING\tpackage manager timed out; pending transaction kept for retry\n");
                    } else if (package_state_unchanged(failed, state) &&
                               !failed.value("repair_scripts_quarantined", false)) {
                        fs::remove(path);
                        std::fprintf(stderr,
                                     "WARNING\tfailed package command left package state unchanged\n");
                    } else {
                        failed["helper_failed"] = true;
                        failed["helper_failed_at"] = now_text();
                        if (repairing) {
                            failed["repair_failed"] = true;
                            failed["repair_failed_at"] = now_text();
                        }
                        write_json(path, failed);
                        std::fprintf(stderr, "REPAIR_REQUIRED\t%s\t%s\t%s\n",
                                     failed.value("app_id", "").c_str(),
                                     failed.value("action", "").c_str(),
                                     failed.value("package", "").c_str());
                        if (repairing)
                            std::fprintf(stderr, "REPAIR_FAILED\t%s\tRecovery remains available\n",
                                         failed.value("package", "").c_str());
                    }
                }
            } catch (...) {
                std::fprintf(stderr, "REPAIR_FAILED\t%s\tUnable to persist recovery state\n",
                             value.c_str());
            }
        }
        std::fprintf(stderr, "ERROR\t%s\n", error.what());
        unlock_transaction(fd);
        return 1;
    }
}

void record_completed(const json &pending, const std::string &version)
{
    json completed = read_json(completed_path());
    if (!completed.is_object()) completed = json::object();
    std::string tx = pending.value("transaction_id", "");
    const std::string repair_outcome = pending.value("repair_outcome", "");
    const std::string result_action = repair_outcome == "rolled_back" ? "repair-rollback" :
        (repair_outcome == "restored" ? "repair-restored" : pending.value("action", ""));
    completed[tx] = {{"transaction_id", tx}, {"action", pending.value("action", "")},
                     {"result_action", result_action},
                     {"app_id", pending.value("app_id", "")}, {"package", pending.value("package", "")},
                     {"version", version}, {"completed_at", now_text()}};
    while (completed.size() > 32) {
        auto oldest = completed.begin();
        for (auto item = completed.begin(); item != completed.end(); ++item)
            if (item.value().value("completed_at", "") < oldest.value().value("completed_at", "")) oldest = item;
        completed.erase(oldest);
    }
    write_json(completed_path(), completed);
}

void persist_successful_install_locked(const json &pending, const json &app,
                                       const std::string &key, const std::string &package,
                                       const std::string &version)
{
    json records = installed_records();
    const std::vector<std::string> files = package_files(package);
    records[key] = {{"package", package},
                    {"version", version},
                    {"deb_path", pending.value("deb_path", "")},
                    {"installed_at", now_text()},
                    {"title", localized(app, "title")},
                    {"exec", applaunch_exec(app)},
                    {"files", files}};
    write_json(installed_path(), records);
    record_completed(pending, version);
    fs::remove(pending_path());
}

std::string finalize_package(const std::string &action, const std::string &id, const std::string &tx, int &rc,
                             bool trigger_report_flush = true)
{
    std::ostringstream out;
    int fd = -1;
    bool report_install = false;
    bool report_skipped_snapshot = false;
    std::string report_package;
    std::string report_uuid;
    std::string report_skip_reason;
    try {
        lock_transaction(fd);
        json pending = read_json(pending_path());
        if (!pending.is_object() || pending.empty()) {
            json completed = read_json(completed_path());
            if (completed.is_object() && completed.contains(tx)) {
                const json &item = completed[tx];
                emit(out, "PACKAGE_RESULT", item.value("result_action", action),
                     item.value("app_id", id), item.value("package", ""),
                     item.value("version", ""));
                rc = 0; unlock_transaction(fd); return out.str();
            }
            throw std::runtime_error("no pending package transaction");
        }
        if (pending.value("transaction_id", "") != tx || pending.value("action", "") != action)
            throw std::runtime_error("pending package transaction does not match finalize request");
        if (!pending.value("helper_completed", false)) throw std::runtime_error("package helper completion was not recorded");
        std::string package = pending.value("package", "");
        auto state = package_state(package);
        json app = pending.value("app_snapshot", json::object());
        std::string key = app_key(app);
        json records = installed_records();
        const bool repaired = pending.value("repair_requested", false);
        const std::string repair_outcome = pending.value("repair_outcome", "");
        if (repaired && repair_outcome == "restored") {
            const std::string previous_version = pending.value("previous_version", "");
            if (!state.known || !state.installed || state.version != previous_version)
                throw std::runtime_error("previous package version was not restored: " + package);
            record_completed(pending, state.version);
            fs::remove(pending_path());
            emit(out, "PROGRESS", "repair", 1, 1, 100, "Previous version restored");
            emit(out, "PACKAGE_REPAIRED", id, package,
                 pending.value("repair_detail", "Previous package version restored"));
            emit(out, "PACKAGE_RESULT", "repair-restored", key, package, state.version);
        } else if (repaired && repair_outcome == "rolled_back") {
            if (!state.known || state.installed)
                throw std::runtime_error("broken package is still installed after repair: " + package);
            records.erase(key);
            records.erase(id);
            write_json(installed_path(), records);
            record_completed(pending, "");
            fs::remove(pending_path());
            emit(out, "PROGRESS", "repair", 1, 1, 100, "Package state repaired");
            emit(out, "PACKAGE_REPAIRED", id, package,
                 pending.value("repair_detail", "Broken package removed"));
            emit(out, "PACKAGE_RESULT", "repair-rollback", key, package, "");
        } else if (action == "uninstall") {
            if (!state.known || state.installed) throw std::runtime_error("package is still installed after uninstall: " + package);
            records.erase(key); records.erase(id);
            write_json(installed_path(), records);
            record_completed(pending, "");
            fs::remove(pending_path());
            emit(out, "PROGRESS", "uninstall", 1, 1, 100, "Remove complete");
            if (repaired)
                emit(out, "PACKAGE_REPAIRED", id, package,
                     pending.value("repair_detail", "Interrupted uninstall completed"));
            emit(out, "UNINSTALLED", id);
            emit(out, "PACKAGE_RESULT", action, key, package, "");
        } else {
            if (!state.known || !state.installed) throw std::runtime_error("package is not installed after " + action + ": " + package);
            std::string expected = pending.value("expected_package_version", "");
            if (expected.empty() || state.version != expected) throw std::runtime_error(action + " did not install the expected package version");
            persist_successful_install_locked(pending, app, key, package, state.version);
            emit(out, "PROGRESS", action == "upgrade" ? "upgrade" : "install", 1, 1, 100,
                 action == "upgrade" ? "Upgrade complete" : "Install complete");
            if (repaired)
                emit(out, "PACKAGE_REPAIRED", id, package,
                     pending.value("repair_detail", "Interrupted package configured"));
            emit(out, action == "upgrade" ? "UPGRADED" : "INSTALLED", key, localized(app, "title"));
            emit(out, "PACKAGE_RESULT", action, key, package, state.version);
            if (action == "install" || action == "reinstall" || action == "upgrade") {
                const bool package_ok =
                    report_package_from_snapshot(app, package, report_package);
                const bool uuid_ok = report_uuid_from_snapshot(app, report_uuid);
                if (package_ok && uuid_ok) {
                    report_install = true;
                } else {
                    report_skipped_snapshot = true;
                    report_skip_reason =
                        !package_ok ? "package snapshot missing, invalid, or mismatched"
                                    : "snapshot uuid missing or invalid";
                }
            }
        }
        rc = 0;
    } catch (const std::exception &error) { emit(out, "ERROR", error.what(), 1); rc = 1; }
    unlock_transaction(fd);
    if (report_install) {
        install_report::RecordOutcome outcome = install_report::RecordOutcome::Skipped;
        try {
            outcome =
                install_report::record_successful_install_checked(
                    state_dir(), report_package, report_uuid);
        } catch (...) {
        }
        if (trigger_report_flush) trigger_install_report_after_install(outcome);
    } else if (report_skipped_snapshot) {
        try {
            install_report::note_report_skipped(state_dir(), report_skip_reason);
        } catch (...) {
        }
    }
    return out.str();
}

void reconcile_pending(bool defer_report_flush)
{
    int fd = -1;
    bool finalize = false;
    std::string action;
    std::string app_id;
    std::string tx;
    try {
        // Best-effort: a helper that is still installing in the background owns
        // the lock, and opening the Store must not wait 30s for it to finish.
        if (!try_lock_transaction(fd)) return;
        if (!fs::exists(pending_path())) {
            unlock_transaction(fd);
            return;
        }
        json pending = read_json(pending_path());
        if (!pending.is_object() || pending.empty()) {
            std::error_code ignored;
            fs::remove(pending_path(), ignored);
            unlock_transaction(fd);
            return;
        }
        action = pending.value("action", "");
        app_id = pending.value("app_id", "");
        tx = pending.value("transaction_id", "");
        const std::string package = pending.value("package", "");
        if ((action != "install" && action != "reinstall" && action != "upgrade" &&
             action != "uninstall") || app_id.empty() || tx.empty() || package.empty()) {
            std::error_code ignored;
            fs::remove(pending_path(), ignored);
            unlock_transaction(fd);
            return;
        }
        const PackageState state = package_state(package);
        const std::string expected = pending.value("expected_package_version", "");
        const bool terminal = state.known &&
            (action == "uninstall" ? !state.installed
                                   : state.installed && !expected.empty() && state.version == expected);
        const bool changed_from_previous = !pending.value("previously_installed", false) ||
            pending.value("previous_version", "") != state.version;
        const bool applied = terminal &&
            (action == "uninstall" ? pending.value("previously_installed", false)
                                   : changed_from_previous);
        const std::string repair_outcome = pending.value("repair_outcome", "");
        const bool repaired_terminal = pending.value("repair_completed", false) &&
            ((repair_outcome == "rolled_back" && state.known && !state.installed) ||
             (repair_outcome == "restored" && state.known && state.installed &&
              state.version == pending.value("previous_version", "")));
        if (repaired_terminal) {
            finalize = true;
        } else if (pending.value("helper_completed", false)) {
            if (terminal) {
                finalize = true;
            } else if (state.known) {
                pending["helper_completed"] = false;
                pending["helper_started"] = false;
                pending["recovery_reason"] = "package state changed before finalization";
                write_json(pending_path(), pending);
            }
        } else if (applied) {
            pending["helper_completed"] = true;
            pending["recovered_after_interruption"] = true;
            pending["helper_completed_at"] = now_text();
            write_json(pending_path(), pending);
            finalize = true;
        }
        unlock_transaction(fd);
        fd = -1;
    } catch (...) {
        unlock_transaction(fd);
        return;
    }
    if (finalize) {
        int ignored = 0;
        finalize_package(action, app_id, tx, ignored, !defer_report_flush);
    }
}

enum class SnapshotLockStatus {
    Acquired,
    Busy,
    Unavailable,
};

SnapshotLockStatus try_lock_snapshot_for_tick(int &fd)
{
    fd = -1;
    const fs::path lock = state_dir() / "package-transaction.lock";
    fd = ::open(lock.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) return SnapshotLockStatus::Unavailable;
    for (;;) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) return SnapshotLockStatus::Acquired;
        const int error = errno;
        if (error == EINTR) continue;
        ::close(fd);
        fd = -1;
        if (error == EWOULDBLOCK || error == EAGAIN) return SnapshotLockStatus::Busy;
        return SnapshotLockStatus::Unavailable;
    }
}

bool read_regular_pending_for_tick(json &pending)
{
    const fs::path path = pending_path();
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) return false;
    if (!S_ISREG(info.st_mode)) return false;
    if (info.st_size < 0 || info.st_size > 1024 * 1024) return false;
    json value = read_json(path);
    if (!value.is_object() || value.empty()) return false;
    pending = std::move(value);
    return true;
}

bool tick_pending_candidate(const json &pending, PendingInstallCandidate &candidate)
{
    return parse_pending_install_candidate(pending, pending_path().string(), candidate);
}

enum class TickHandoffStatus {
    Nothing,
    Settled,
    Busy,
    Retry,
    Rejected,
};

struct TickHandoffResult {
    TickHandoffStatus status = TickHandoffStatus::Nothing;
    bool report_enqueued = false;
};

bool verified_successful_pending_state(const PendingInstallCandidate &candidate)
{
    const PackageState state = package_state(candidate.package);
    return state.known && state.installed &&
           state.version == candidate.expected_version;
}

// Best-effort hand-off for a background helper that completed while the UI was
// gone.  Only a strictly verified completed install/reinstall/upgrade is
// finalized here, with one shared persistence path and candidate validation.
// Invalid, incomplete, mismatched or rollback/restore pending records are left
// untouched.  Lock-busy / state-write failures keep the pending record for a
// later retry and are reported so a stopped user timer can be restored.
TickHandoffResult attempt_tick_handoff(bool skip_tick_when_lock_busy = false)
{
    try {
        json pending;
        if (!read_regular_pending_for_tick(pending)) return {};
        PendingInstallCandidate candidate;
        if (!tick_pending_candidate(pending, candidate)) return {};
        int fd = -1;
        const SnapshotLockStatus lock = try_lock_snapshot_for_tick(fd);
        if (lock != SnapshotLockStatus::Acquired) {
            if (skip_tick_when_lock_busy && lock == SnapshotLockStatus::Busy)
                return {TickHandoffStatus::Busy, false};
            // Never treat a wrong-version/unknown-dpkg pending record as new
            // work.  Only a package state that already satisfies the pending
            // success expectation needs a retry wake.
            bool verified = false;
            try {
                verified = verified_successful_pending_state(candidate);
            } catch (...) {
                return {TickHandoffStatus::Retry, false};
            }
            if (!verified) return {TickHandoffStatus::Rejected, false};
            return {lock == SnapshotLockStatus::Busy ? TickHandoffStatus::Busy
                                                     : TickHandoffStatus::Retry,
                    false};
        }
        std::string report_package;
        std::string report_uuid;
        std::string report_skip_reason;
        bool report_ready = false;
        TickHandoffStatus status = TickHandoffStatus::Nothing;
        try {
            json current;
            PendingInstallCandidate current_candidate;
            if (!read_regular_pending_for_tick(current) ||
                !tick_pending_candidate(current, current_candidate)) {
                status = TickHandoffStatus::Nothing;
            } else {
                const PackageState state = package_state(current_candidate.package);
                if (!state.known || !state.installed ||
                    state.version != current_candidate.expected_version) {
                    status = TickHandoffStatus::Rejected;
                } else {
                    const json app = current.value("app_snapshot", json::object());
                    const std::string key = app_key(app);
                    std::string snapshot_package;
                    if (key.empty() ||
                        !report_package_from_snapshot(app, current_candidate.package,
                                                      snapshot_package)) {
                        status = TickHandoffStatus::Rejected;
                    } else {
                        const bool uuid_ok =
                            report_uuid_from_snapshot(app, report_uuid);
                        persist_successful_install_locked(current, app, key,
                                                          current_candidate.package,
                                                          state.version);
                        if (uuid_ok) {
                            report_package = snapshot_package;
                            report_ready = true;
                        } else {
                            report_skip_reason = "snapshot uuid missing or invalid";
                        }
                        status = TickHandoffStatus::Settled;
                    }
                }
            }
        } catch (...) {
            // Lock unavailability or installed/completed state write failure:
            // preserve the pending record for a later retry.
            status = TickHandoffStatus::Retry;
        }
        unlock_transaction(fd);
        if (status == TickHandoffStatus::Settled) {
            if (!report_ready) {
                try {
                    install_report::note_report_skipped(state_dir(),
                                                        report_skip_reason);
                } catch (...) {
                }
                return {TickHandoffStatus::Settled, false};
            }
            bool enqueued = false;
            try {
                const install_report::RecordOutcome outcome =
                    install_report::record_successful_install_checked(
                        state_dir(), report_package, report_uuid);
                enqueued = outcome != install_report::RecordOutcome::Skipped;
            } catch (...) {
            }
            return {TickHandoffStatus::Settled, enqueued};
        }
        return {status, false};
    } catch (...) {
        return {};
    }
}

void finish_tick_handoff_after_run()
{
    try {
        const TickHandoffResult late = attempt_tick_handoff();
        if (late.status == TickHandoffStatus::Settled && late.report_enqueued) {
            // A helper completed after the tick's entry check (or during its
            // final stop).  The event is now persisted; request the same
            // detached flush / timer refresh used by normal CLI finalization.
            (void)install_report::request_detached_flush(state_dir());
        } else if (late.status == TickHandoffStatus::Busy ||
                   late.status == TickHandoffStatus::Retry) {
            // The tick may have stopped the timer while the verified pending
            // record still needed a retry (transaction lock busy or temporary
            // state-write failure).  Restore the stopped timer once; `start`
            // is a no-op when the timer is still active.
            install_report::start_install_report_timer(state_dir());
        }
    } catch (...) {
    }
}

std::string legacy_package(const std::string &action, const std::string &id, int &rc)
{
    std::string prepared = prepare_package(action, id, rc);
    if (rc != 0) return prepared;
    json pending = read_json(pending_path());
    const bool repairing = pending.value("repair_requested", false);
    std::string helper_action = repairing ? "repair" :
        (action == "uninstall" ? "uninstall" : "install");
    std::string value = repairing ? pending.value("package", "") :
        (action == "uninstall" ? pending.value("package", "") : pending.value("deb_path", ""));
    json app = pending.value("app_snapshot", json::object());
    std::string package = pending.value("package", "");
    std::vector<std::string> candidates = {"/usr/lib/" + package + "/" + package + "_zero_device",
                                           "/usr/bin/" + package, "/usr/lib/" + package + "/" + package};
    if (package_helper(helper_action, value, !repairing && action == "reinstall", false,
                       action == "uninstall" ? "" : desktop_path(app),
                       candidates, pending.value("transaction_id", ""), pending_path().string()) != 0) {
        rc = 1;
        return prepared + "ERROR\tpackage helper failed\t1\n";
    }
    return prepared + finalize_package(action, id, pending.value("transaction_id", ""), rc);
}

std::string fetch_screenshots(const std::string &wanted, int &rc)
{
    std::ostringstream out;
    bool found = false;
    size_t downloaded = 0;
    for (const auto &source : load_config().value("registries", json::array())) {
        const std::string registry_url = source.value("url", "");
        if (registry_url.empty()) continue;
        const fs::path path = registry_cache(registry_url);
        json record = read_json(path);
        if (!record.is_object()) continue;
        json matched;
        for (const char *collection : {"full", "index"}) {
            for (const auto &app : record.value(collection, json::object()).value("apps", json::array())) {
                if (app.is_object() && app_key(app) == wanted) { matched = app; break; }
            }
            if (matched.is_object()) break;
        }
        if (!matched.is_object()) continue;
        found = true;
        const json assets = matched.value("assets", json::object());
        const json refs = assets.contains("screenshots") ? assets["screenshots"]
                                                         : matched.value("screenshots", json::array());
        json local = json::array();
        for (const auto &ref : string_list(refs)) {
            ArtworkTask task = artwork_task(registry_url, ref, wanted, true);
            if (task.download.url.empty()) continue;
            bool ok = fs::exists(task.download.destination) &&
                      fs::file_size(task.download.destination) > 0;
            if (!ok) {
                try { curl_download(task.download.url, task.download.destination); }
                catch (...) {}
                ok = fs::exists(task.download.destination) &&
                     fs::file_size(task.download.destination) > 0;
            }
            if (!ok) continue;
            local.push_back(task.download.destination);
            emit(out, "SCREENSHOT", wanted, task.download.destination);
            ++downloaded;
        }
        record["screenshots"][wanted] = std::move(local);
        write_json(path, record);
        break;
    }
    if (!found) {
        emit(out, "ERROR", "app not found", wanted);
        rc = 1;
    } else if (downloaded == 0) {
        emit(out, "SCREENSHOTS", wanted, 0);
    }
    return out.str();
}

std::string dispatch(const std::vector<std::string> &args, int &rc)
{
    rc = 0;
    std::ostringstream out;
    if (args.empty()) { emit(out, "ERROR", "missing command"); rc = 1; return out.str(); }
    const std::string &command = args[0];
    if (command == "--clear-registry-cache") {
        clear_registry_cache();
        emit(out, "CACHE_CLEARED", "registry");
        return out.str();
    }
    if (command == "--flush-install-reports" && args.size() >= 2) {
        // Internal one-shot detached helper mode: perform one bounded flush
        // pass and exit without spawning anything else or writing stdout.
        install_report::flush_pending_reports(fs::path(args[1]));
        return out.str();
    }
    if (command == "--fetch-screenshots" && args.size() >= 2)
        return fetch_screenshots(args[1], rc);
    if (command == "--summary" || command == "--summary-sync-if-empty") {
        reconcile_pending(true);
        if (command == "--summary-sync-if-empty" && load_records(false).empty()) sync_all();
        return summary_output();
    }
    if (command == "--package-status") return package_status_output(rc);
    if (command == "--registries") return registries_output();
    if (command == "--regions") return regions_output();
    if (command == "--sync-status") {
        std::lock_guard<std::mutex> lock(g_status_mutex);
        emit(out, "STATUS", g_sync_status.value("running", false) ? "1" : "0",
             g_sync_status.value("cancel_requested", false) ? "1" : "0", g_sync_status.value("url", ""),
             g_sync_status.value("detail", ""), g_sync_status.value("percent", -1),
             g_sync_status.value("phase", ""), g_sync_status.value("updated_at", ""));
        return out.str();
    }
    if (command == "--sync") {
        auto records = sync_all(); size_t ok = 0, cached = 0, failed = 0, apps = 0;
        for (const auto &record : records) { std::string status = record.value("status", ""); if (status == "ok") ++ok; else if (status == "cached") ++cached; else ++failed; apps += record.value("index", json::object()).value("apps", json::array()).size(); }
        const bool cancelled = !records.empty() && records[0].value("cancelled", false);
        const std::string message = cancelled ? "Sync cancelled" :
            (ok == 0 ? "No registry could be reached" : "Catalog synced");
        emit(out, "SYNC", ok, cached, failed, apps, message);
        if (cancelled || ok == 0) rc = 1;
        return out.str();
    }
    if (command == "--registry-config") return config_output(load_config());
    if (command == "--replace-registry-config" && args.size() >= 2) {
        try {
            json incoming = json::parse(args[1]);
            if (!incoming.is_object()) throw std::runtime_error("expected an object");
            json config = normalize_config(incoming);
            RegistryLock lock("registry-config.lock");
            save_config(config); return config_output(config);
        } catch (const std::exception &error) { emit(out, "ERROR", std::string("invalid registry config: ") + error.what()); rc = 1; return out.str(); }
    }
    if (command == "--set-region" && args.size() >= 2) {
        if (args[1] != "auto" && args[1] != "default" && args[1] != "CN") { emit(out, "ERROR", "unknown region", args[1]); rc = 1; return out.str(); }
        RegistryLock lock("registry-config.lock");
        json config = load_config(); select_region(config, args[1]); save_config(config);
        emit(out, "REGION", config.value("region", "auto"), args[1] == "CN" ? "China" : (args[1] == "auto" ? "Auto" : "Default"),
             config.value("active_region", "default") == "CN" ? kCnUrl : kDefaultUrl, config.value("active_region", "default")); return out.str();
    }
    if (command == "--add-registry" || command == "--edit-registry" ||
        command == "--remove-registry" || command == "--enable-registry" || command == "--disable-registry") {
        emit(out, "ERROR", "custom registries are not supported; use region selection");
        rc = 1;
        return out.str();
    }
    if (command == "--plan" && args.size() >= 2) return plan_output(args[1], rc);
    if (command == "--repair-package-transaction" && args.size() >= 2)
        return repair_package_transaction(args[1], rc);
    if (command == "--prepare-package" && args.size() >= 3) return prepare_package(args[1], args[2], rc);
    if (command == "--finalize-package" && args.size() >= 4) return finalize_package(args[1], args[2], args[3], rc);
    if ((command == "--install" || command == "--reinstall" || command == "--upgrade" || command == "--uninstall") && args.size() >= 2) {
        if (geteuid() != 0) { emit(out, "ERROR", "legacy package operations require root", 1); rc = 1; return out.str(); }
        return legacy_package(command.substr(2), args[1], rc);
    }
    emit(out, "ERROR", "unknown native backend command", command); rc = 1; return out.str();
}

}  // namespace

#ifdef APPSTORE_NATIVE_IN_PROCESS_TEST
std::string native_test_sync_registry(const std::string &url, const std::string &index)
{
    g_sync_cancel = false;
    return sync_registry({{"url", url}, {"name", "Test catalog"}}, json::parse(index)).dump();
}
#endif

void native_request_sync_cancel() { g_sync_cancel = true; }
void native_request_package_cancel() { g_package_cancel = true; }
void native_backend_set_ui_context(bool enabled) { g_ui_backend_context.store(enabled); }
void native_backend_shutdown()
{
    try { install_report::shutdown_async_flush(); }
    catch (...) {}
}

std::string native_backend_capture(const std::vector<std::string> &args, int *rc)
{
    ensure_dirs();
    int result = 0;
    std::string output;
    try { output = dispatch(args, result); }
    catch (const std::exception &error) {
        std::ostringstream text;
        emit(text, "ERROR", error.what(), 1);
        output = text.str();
        result = 1;
    }
    if (rc) *rc = result;
    if (!args.empty()) {
        const std::string &command = args[0];
        const bool triggers_report =
            command == "--summary" || command == "--summary-sync-if-empty" ||
            command == "--sync";
        if (triggers_report) trigger_install_report_controlled_flush();
    }
    return output;
}

bool is_native_package_helper_invocation(int argc, char **argv)
{
    return argc > 1 && argv && std::string(argv[1]) == "--package-helper";
}

bool is_native_backend_invocation(int argc, char **argv)
{
    return argc > 1 && argv && std::string(argv[1]).rfind("--", 0) == 0;
}

int native_backend_main(int argc, char **argv)
{
    if (argc > 1 && argv && argv[1] &&
        std::string(argv[1]) == "--install-report-tick") {
        if (argc != 2) return 2;
        const TickHandoffResult initial = attempt_tick_handoff(true);
        if (initial.status == TickHandoffStatus::Busy) return 0;
        // A persistent retryable entry hand-off must not stop this tick's
        // timer (which would be restarted immediately by the post-tick check,
        // resetting the 1s activation on every cycle).  Leave the timer
        // schedule untouched, keep pending for the normal 30s retry cycle and
        // still process other already-persisted due report files.
        const bool allow_stop = initial.status != TickHandoffStatus::Retry;
        const int tick_rc =
            install_report::run_install_report_tick(state_dir(), allow_stop);
        if (allow_stop) finish_tick_handoff_after_run();
        return tick_rc;
    }
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    int rc = 0;
    std::string output = native_backend_capture(args, &rc);
    std::fwrite(output.data(), 1, output.size(), stdout);
    return rc;
}

#if !defined(_WIN32)
static volatile sig_atomic_t g_package_helper_parent = 0;

static void package_helper_sigterm(int, siginfo_t *info, void *)
{
    if (!info) return;
    if (info->si_pid == 1) _exit(128 + SIGTERM);
    if (g_package_helper_parent > 1 && info->si_pid == g_package_helper_parent)
        ::kill(info->si_pid, SIGKILL);
}

static void configure_package_helper_signals()
{
    g_package_helper_parent = getppid();
    std::signal(SIGHUP, SIG_IGN);
    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction action {};
    action.sa_sigaction = package_helper_sigterm;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
}
#endif

int native_package_helper_main(int argc, char **argv)
{
#if !defined(_WIN32)
    configure_package_helper_signals();
#endif
    std::string action, value, desktop, transaction, pending;
    bool reinstall = false;
    bool force_overwrite = false;
    std::vector<std::string> execs;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (arg == "--package-helper") action = next();
        else if (arg == "--package-value") value = next();
        else if (arg == "--package-reinstall") reinstall = true;
        else if (arg == "--package-force-overwrite") force_overwrite = true;
        else if (arg == "--package-desktop") desktop = next();
        else if (arg == "--package-exec") execs.push_back(next());
        else if (arg == "--package-transaction") transaction = next();
        else if (arg == "--package-pending-path") pending = next();
    }
    return package_helper(action, value, reinstall, force_overwrite, desktop, execs,
                          transaction, pending);
}

bool run_backend_process_mode(int argc, char **argv, int *exit_code)
{
    if (!is_native_package_helper_invocation(argc, argv) &&
        !is_native_backend_invocation(argc, argv))
        return false;
    const int result = is_native_package_helper_invocation(argc, argv)
        ? native_package_helper_main(argc, argv)
        : native_backend_main(argc, argv);
    if (exit_code) *exit_code = result;
    return true;
}

}  // namespace appstore
