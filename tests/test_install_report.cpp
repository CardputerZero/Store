/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "../main/backend/appstore_install_report.hpp"
#include "json.hpp"

#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef APPSTORE_USE_LIBCURL
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

int checks = 0;
#define CHECK(condition)                                                                      \
    do {                                                                                      \
        ++checks;                                                                             \
        if (!(condition)) {                                                                   \
            std::cerr << "FAIL " << __LINE__ << ": " #condition "\n";                         \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

void write_file(const fs::path &path, const std::string &value)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    output.close();
    CHECK(output.good());
}

bool readonly_directory_fault_enforceable(const fs::path &path, std::string *reason)
{
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        if (reason) *reason = "target directory is not accessible";
        return false;
    }
    const mode_t saved_mode = info.st_mode & 0777;
    const fs::path probe =
        path / (".readonly-probe-" + std::to_string(getpid()) + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (chmod(path.c_str(), saved_mode & ~0222) != 0) {
        if (reason) *reason = "chmod removing write bits failed";
        return false;
    }
    errno = 0;
    const int probe_fd =
        ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    const int probe_error = errno;
    if (probe_fd >= 0) {
        ::close(probe_fd);
    }
    const bool restored = chmod(path.c_str(), saved_mode) == 0;
    std::error_code ignored;
    fs::remove(probe, ignored);
    CHECK(restored);
    CHECK(!fs::exists(probe));
    if (probe_fd >= 0) {
        if (reason) *reason = "write probe succeeded after removing write bits";
        return false;
    }
    if (probe_error == EACCES || probe_error == EPERM) {
        return true;
    }
    if (reason) {
        *reason = "write probe failed with unexpected errno " + std::to_string(probe_error);
    }
    return false;
}

void package_name_cases()
{
    using appstore::install_report::valid_debian_package_name;
    CHECK(valid_debian_package_name("ab"));
    CHECK(valid_debian_package_name("demo-package"));
    CHECK(valid_debian_package_name("libfoo2+bar.baz-1"));
    CHECK(valid_debian_package_name("a1"));
    CHECK(valid_debian_package_name(std::string(255, 'a')));
    CHECK(!valid_debian_package_name(""));
    CHECK(!valid_debian_package_name("a"));
    CHECK(!valid_debian_package_name("-abc"));
    CHECK(!valid_debian_package_name(".abc"));
    CHECK(!valid_debian_package_name("Abc"));
    CHECK(!valid_debian_package_name("demo_package"));
    CHECK(!valid_debian_package_name("demo package"));
    CHECK(!valid_debian_package_name("demo/package"));
    CHECK(!valid_debian_package_name(std::string(256, 'a')));
}

void report_url_cases()
{
    using appstore::install_report::normalize_report_url;
    std::string endpoint;
    CHECK(normalize_report_url("https://localhost:8443", endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    CHECK(normalize_report_url("https://localhost:8443/", endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    CHECK(normalize_report_url("https://installations.test/v1/installations", endpoint));
    CHECK(endpoint == "https://installations.test/v1/installations");
    CHECK(normalize_report_url("https://127.0.0.1:4443/v1/installations", endpoint));
    CHECK(endpoint == "https://127.0.0.1:4443/v1/installations");
    for (const char *bad : {"", "http://localhost/v1/installations",
                            "https://localhost/other", "https://localhost/v1/installations?x=1",
                            "https://localhost/v1/installations#fragment",
                            "https://user@localhost/v1/installations",
                            "https://localhost:0/v1/installations",
                            "https://localhost:99999/v1/installations",
                            "https:///v1/installations", "https://local host/v1/installations",
                            "ftp://localhost/v1/installations", " HTTPS://localhost/v1/installations"}) {
        endpoint = "unchanged";
        CHECK(!normalize_report_url(bad, endpoint));
        CHECK(endpoint.empty());
    }
}

void serial_cases()
{
    using appstore::install_report::parse_cpuinfo_serial;
    using appstore::install_report::parse_serial_text;
    std::string normalized;
    std::string raw("  AbCdEF0123456789 \r\n");
    raw.push_back('\0');
    CHECK(parse_serial_text(raw, normalized));
    CHECK(normalized == "abcdef0123456789");
    CHECK(parse_serial_text(std::string("\0 00001234ABCDEF01\0", 19), normalized));
    CHECK(normalized == "00001234abcdef01");
    CHECK(parse_serial_text("\r\n\t0000000000000001\0", normalized));
    CHECK(normalized == "0000000000000001");
    for (const std::string &bad : {std::string(), std::string("1234"),
                                  std::string("00001234abcdef0"), std::string("00001234abcdef012"),
                                  std::string("0000000000000000"), std::string("00001234abcdefg1"),
                                  std::string("0000 1234abcdef0"), std::string("00001234ABCDEF0Z"),
                                  std::string("00001234\0abcdef0", 16)}) {
        CHECK(!parse_serial_text(bad, normalized));
        CHECK(normalized.empty());
    }
    CHECK(parse_cpuinfo_serial("Hardware\t: BCM2835\nSerial\t\t: 10000000ABCDEF01\n", normalized));
    CHECK(normalized == "10000000abcdef01");
    CHECK(parse_cpuinfo_serial("  Serial  : abcdEF0123456789 \n", normalized));
    CHECK(normalized == "abcdef0123456789");
    CHECK(!parse_cpuinfo_serial("Hardware\t: BCM2835\nRevision\t: 0000\n", normalized));
    CHECK(normalized.empty());
    CHECK(!parse_cpuinfo_serial("Serial\t: not-a-serial\n", normalized));
}

void hash_and_payload_cases()
{
    using appstore::install_report::build_install_payload;
    using appstore::install_report::sha256_hex;
    CHECK(sha256_hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex("") ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    const std::string hash = sha256_hex("00001234abcdef01");
    CHECK(hash == "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3");
    std::string payload;
    CHECK(build_install_payload(hash, "demo-package", payload));
    CHECK(payload.size() <= 1024);
    CHECK(payload.find("00001234abcdef01") == std::string::npos);
    const json body = json::parse(payload);
    CHECK(body.is_object());
    CHECK(body.size() == 3);
    CHECK(body.contains("schema_version") && body["schema_version"].is_number_integer());
    CHECK(body["schema_version"].get<int>() == 1);
    CHECK(body.contains("device_hash") && body["device_hash"].is_string());
    CHECK(body["device_hash"].get<std::string>() == hash);
    CHECK(body.contains("package") && body["package"].is_string());
    CHECK(body["package"].get<std::string>() == "demo-package");
    CHECK(!body.contains("version"));
    CHECK(!build_install_payload("EBCC6132FFEE6E8FC64D8E93722F796749C8234EDED33FC87F6813E317ADD2A3",
                                 "demo-package", payload));
    CHECK(!build_install_payload("abc", "demo-package", payload));
    CHECK(!build_install_payload(hash, "Bad_Package", payload));
    CHECK(payload.empty());
}

void status_cases()
{
    using appstore::install_report::DeliveryOutcome;
    using appstore::install_report::classify_http_status;
    for (long status : {200L, 201L, 202L, 204L, 299L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Delivered);
    for (long status : {0L, 408L, 429L, 500L, 502L, 503L, 599L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Retry);
    for (long status : {301L, 302L, 307L, 400L, 401L, 403L, 404L, 409L, 415L, 422L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Permanent);
}

json load_queue(const fs::path &state_dir)
{
    std::ifstream input(state_dir / "install-reports.json");
    CHECK(static_cast<bool>(input));
    json value;
    input >> value;
    return value;
}

std::vector<fs::path> staged_files(const fs::path &state_dir)
{
    std::vector<fs::path> files;
    const fs::path staged_dir = state_dir / "install-reports.staged";
    if (!fs::exists(staged_dir)) return files;
    for (const auto &entry : fs::directory_iterator(staged_dir)) {
        if (entry.is_regular_file()) files.push_back(entry.path());
    }
    return files;
}

void queue_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::record_successful_install;
    char temp[] = "/tmp/appstore-install-report-unit.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, " 00001234ABCDEF01 \n\0");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://localhost:8443/v1/installations", 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");

    record_successful_install(state, "demo-package");
    json queue = load_queue(state);
    CHECK(queue["schema_version"] == 1);
    CHECK(queue["entries"].size() == 1);
    const json &entry = queue["entries"][0];
    CHECK(entry["package"] == "demo-package");
    CHECK(entry["device_hash"] ==
          "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3");
    CHECK(entry["attempts"] == 0);
    CHECK(entry["next_attempt_at"] == 0);
    CHECK(entry["endpoint"] == "https://localhost:8443/v1/installations");
    CHECK(entry["id"].is_string() && !entry["id"].get<std::string>().empty());
    struct stat info {};
    CHECK(stat((state / "install-reports.json").c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    const ino_t initial_inode = info.st_ino;
    for (const auto &entry : fs::directory_iterator(state)) {
        CHECK(entry.path().filename().string().find("install-reports.json.tmp") != 0);
    }
    const std::string queue_text = read_file(state / "install-reports.json");
    CHECK(queue_text.find("00001234abcdef01") == std::string::npos);
    CHECK(queue_text.find("00001234ABCDEF01") == std::string::npos);

    record_successful_install(state, "demo-package");
    CHECK(load_queue(state)["entries"].size() == 1);
    CHECK(stat((state / "install-reports.json").c_str(), &info) == 0);
    CHECK(info.st_ino == initial_inode);
    record_successful_install(state, "other-package");
    CHECK(load_queue(state)["entries"].size() == 2);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://unmatched.invalid/v1/installations", 1);
    record_successful_install(state, "demo-package");
    CHECK(load_queue(state)["entries"].size() == 3);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://localhost:8443/v1/installations", 1);

    record_successful_install(state, "Bad_Package");
    CHECK(load_queue(state)["entries"].size() == 3);

    write_file(serial_file, "0000000000000000");
    record_successful_install(state, "demo-package");
    CHECK(load_queue(state)["entries"].size() == 3);
    fs::remove(serial_file);
    record_successful_install(state, "demo-package");
    CHECK(load_queue(state)["entries"].size() == 3);
    write_file(serial_file, "00001234abcdef01");

    const fs::path disabled_state = root / "disabled-state";
    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    record_successful_install(disabled_state, "demo-package");
    CHECK(!fs::exists(disabled_state / "install-reports.json"));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "http://localhost:8443/v1/installations", 1);
    record_successful_install(disabled_state, "demo-package");
    CHECK(!fs::exists(disabled_state / "install-reports.json"));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://localhost:8443/v1/installations", 1);

    const fs::path noop_state = root / "noop-state";
    flush_pending_reports(noop_state);
    CHECK(!fs::exists(noop_state / "install-reports.json"));
    struct stat before_noop {};
    CHECK(stat((state / "install-reports.json").c_str(), &before_noop) == 0);
    const std::string before_text = read_file(state / "install-reports.json");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://other.invalid/v1/installations", 1);
    flush_pending_reports(state);
    struct stat after_noop {};
    CHECK(stat((state / "install-reports.json").c_str(), &after_noop) == 0);
    CHECK(after_noop.st_ino == before_noop.st_ino);
    CHECK(after_noop.st_mtim.tv_sec == before_noop.st_mtim.tv_sec &&
          after_noop.st_mtim.tv_nsec == before_noop.st_mtim.tv_nsec);
    CHECK(read_file(state / "install-reports.json") == before_text);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://localhost:8443/v1/installations", 1);

    const fs::path concurrent_state = root / "concurrent-state";
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 6; ++thread) {
        threads.emplace_back([&, thread]() {
            for (int index = 0; index < 5; ++index)
                record_successful_install(
                    concurrent_state,
                    "demo-" + std::to_string(thread) + "-" + std::to_string(index));
        });
    }
    for (auto &thread : threads) thread.join();
    // Concurrent writers may either append directly to the main queue or use
    // the staged fallback if the short bounded lock wait expires; merging with
    // an unmatched endpoint proves every event was persisted without network.
    setenv("M5APPSTORE_INSTALL_REPORT_URL",
           "https://unmatched.invalid/v1/installations", 1);
    flush_pending_reports(concurrent_state);
    CHECK(staged_files(concurrent_state).empty());
    json concurrent = load_queue(concurrent_state);
    CHECK(concurrent["entries"].size() == 30);
    std::set<std::string> ids;
    for (const auto &item : concurrent["entries"]) {
        ids.insert(item["id"].get<std::string>());
        CHECK(item["device_hash"] ==
              "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3");
        CHECK(item["endpoint"] == "https://localhost:8443/v1/installations");
    }
    CHECK(ids.size() == 30);
    setenv("M5APPSTORE_INSTALL_REPORT_URL",
           "https://localhost:8443/v1/installations", 1);

    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void first_enqueue_lock_staging_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::record_successful_install;
    char temp[] = "/tmp/appstore-install-report-staging.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, " 00001234ABCDEF01 \n");
    const std::string original_endpoint =
        "https://localhost:8443/v1/installations";
    const std::string unmatched_endpoint =
        "https://unmatched.invalid/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    const fs::path state = root / "state";
    fs::create_directories(state);
    const fs::path lock_path = state / "install-reports.lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(lock_fd >= 0);
    CHECK(flock(lock_fd, LOCK_EX | LOCK_NB) == 0);
    const auto started = std::chrono::steady_clock::now();
    record_successful_install(state, "staged-package");
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(elapsed_ms >= 50);
    CHECK(elapsed_ms < 600);
    CHECK(!fs::exists(state / "install-reports.json"));
    std::vector<fs::path> files = staged_files(state);
    CHECK(files.size() == 1);
    struct stat info {};
    CHECK(stat(files[0].c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    const std::string staged_text = read_file(files[0]);
    CHECK(staged_text.find("00001234abcdef01") == std::string::npos);
    CHECK(staged_text.find("00001234ABCDEF01") == std::string::npos);
    const json staged = json::parse(staged_text);
    CHECK(staged["schema_version"] == 1);
    CHECK(staged["entries"].size() == 1);
    const json &staged_entry = staged["entries"][0];
    CHECK(staged_entry.size() == 6);
    CHECK(staged_entry["package"] == "staged-package");
    CHECK(staged_entry["endpoint"] == original_endpoint);
    CHECK(staged_entry["device_hash"] ==
          "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3");
    CHECK(staged_entry["attempts"] == 0);
    CHECK(staged_entry["next_attempt_at"] == 0);
    CHECK(staged_entry["id"].is_string() &&
          !staged_entry["id"].get<std::string>().empty());
    CHECK(files[0].filename().string() ==
          staged_entry["id"].get<std::string>() + ".json");

    record_successful_install(state, "staged-package");
    files = staged_files(state);
    CHECK(files.size() == 2);
    CHECK(files[0].filename() != files[1].filename());
    const auto flush_started = std::chrono::steady_clock::now();
    flush_pending_reports(state);
    const auto flush_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - flush_started)
                              .count();
    CHECK(flush_ms < 500);
    CHECK(!fs::exists(state / "install-reports.json"));
    CHECK(staged_files(state).size() == 2);
    CHECK(flock(lock_fd, LOCK_UN) == 0);
    ::close(lock_fd);

    // Unmatched endpoint merges the staged files without sending anything.
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    flush_pending_reports(state);
    const json merged = load_queue(state);
    CHECK(merged["entries"].size() == 1);
    CHECK(merged["entries"][0]["package"] == "staged-package");
    CHECK(merged["entries"][0]["endpoint"] == original_endpoint);
    CHECK(merged["entries"][0]["attempts"] == 0);
    CHECK(merged["entries"][0]["next_attempt_at"] == 0);
    CHECK(staged_files(state).empty());
    CHECK(stat((state / "install-reports.json").c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);

    // A staged duplicate of a backed-off main record must be removed without
    // rewriting the main queue or changing its id/attempts/deadline.
    const fs::path dedupe_state = root / "dedupe-state";
    fs::create_directories(dedupe_state);
    const json backed_off = {
        {"schema_version", 1},
        {"entries",
         {{{"id", "main-backed-off"},
           {"device_hash",
            "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3"},
           {"package", "dedupe-package"},
           {"endpoint", original_endpoint},
           {"attempts", 2},
           {"next_attempt_at", 4102444800LL}}}}};
    write_file(dedupe_state / "install-reports.json", backed_off.dump(2) + "\n");
    const std::string dedupe_before = read_file(dedupe_state / "install-reports.json");
    const int dedupe_lock = ::open(
        (dedupe_state / "install-reports.lock").c_str(),
        O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(dedupe_lock >= 0);
    CHECK(flock(dedupe_lock, LOCK_EX | LOCK_NB) == 0);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    record_successful_install(dedupe_state, "dedupe-package");
    CHECK(read_file(dedupe_state / "install-reports.json") == dedupe_before);
    CHECK(staged_files(dedupe_state).size() == 1);
    CHECK(flock(dedupe_lock, LOCK_UN) == 0);
    ::close(dedupe_lock);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    flush_pending_reports(dedupe_state);
    CHECK(read_file(dedupe_state / "install-reports.json") == dedupe_before);
    CHECK(staged_files(dedupe_state).empty());
    const json dedupe_queue = load_queue(dedupe_state);
    CHECK(dedupe_queue["entries"].size() == 1);
    CHECK(dedupe_queue["entries"][0]["id"] == "main-backed-off");
    CHECK(dedupe_queue["entries"][0]["attempts"] == 2);
    CHECK(dedupe_queue["entries"][0]["next_attempt_at"] == 4102444800LL);

    // Cleanup failure: the queue is merged but the staged file stays; callers
    // must see an error (no send) until cleanup succeeds.
    const fs::path cleanup_state = root / "cleanup-state";
    fs::create_directories(cleanup_state);
    const int cleanup_lock = ::open(
        (cleanup_state / "install-reports.lock").c_str(),
        O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(cleanup_lock >= 0);
    CHECK(flock(cleanup_lock, LOCK_EX | LOCK_NB) == 0);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    record_successful_install(cleanup_state, "cleanup-package");
    CHECK(flock(cleanup_lock, LOCK_UN) == 0);
    ::close(cleanup_lock);
    const fs::path cleanup_staged_dir = cleanup_state / "install-reports.staged";
    CHECK(stat(cleanup_staged_dir.c_str(), &info) == 0);
    const mode_t cleanup_saved_mode = info.st_mode & 0777;
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    std::string cleanup_probe_reason;
    if (readonly_directory_fault_enforceable(cleanup_staged_dir,
                                             &cleanup_probe_reason)) {
        CHECK(chmod(cleanup_staged_dir.c_str(), cleanup_saved_mode & ~0222) == 0);
        try {
            flush_pending_reports(cleanup_state);
            CHECK(load_queue(cleanup_state)["entries"].size() == 1);
            CHECK(staged_files(cleanup_state).size() == 1);
        } catch (...) {
            chmod(cleanup_staged_dir.c_str(), cleanup_saved_mode);
            throw;
        }
        CHECK(chmod(cleanup_staged_dir.c_str(), cleanup_saved_mode) == 0);
    } else {
        std::cout << "first_enqueue_lock_staging_cases skipped cleanup permission "
                  << "sub-scenario: " << cleanup_probe_reason
                  << " (target=" << cleanup_staged_dir
                  << ", uid=" << geteuid() << ")\n";
    }
    flush_pending_reports(cleanup_state);
    CHECK(load_queue(cleanup_state)["entries"].size() == 1);
    CHECK(staged_files(cleanup_state).empty());

    // Merge write failure: staged and main queue stay untouched until the
    // state directory is writable again.
    const fs::path merge_state = root / "merge-state";
    fs::create_directories(merge_state);
    const int merge_lock = ::open((merge_state / "install-reports.lock").c_str(),
                                  O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(merge_lock >= 0);
    CHECK(flock(merge_lock, LOCK_EX | LOCK_NB) == 0);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    record_successful_install(merge_state, "merge-package");
    flush_pending_reports(merge_state);
    CHECK(flock(merge_lock, LOCK_UN) == 0);
    ::close(merge_lock);
    CHECK(stat(merge_state.c_str(), &info) == 0);
    const mode_t merge_saved_mode = info.st_mode & 0777;
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    std::string merge_probe_reason;
    if (readonly_directory_fault_enforceable(merge_state, &merge_probe_reason)) {
        CHECK(chmod(merge_state.c_str(), merge_saved_mode & ~0222) == 0);
        try {
            flush_pending_reports(merge_state);
            CHECK(!fs::exists(merge_state / "install-reports.json"));
            CHECK(staged_files(merge_state).size() == 1);
        } catch (...) {
            chmod(merge_state.c_str(), merge_saved_mode);
            throw;
        }
        CHECK(chmod(merge_state.c_str(), merge_saved_mode) == 0);
    } else {
        std::cout << "first_enqueue_lock_staging_cases skipped merge permission "
                  << "sub-scenario: " << merge_probe_reason
                  << " (target=" << merge_state
                  << ", uid=" << geteuid() << ")\n";
    }
    flush_pending_reports(merge_state);
    CHECK(load_queue(merge_state)["entries"].size() == 1);
    CHECK(staged_files(merge_state).empty());

    // Corrupt main queue safety is unchanged: staged fallback must not be
    // merged, removed, or used to overwrite the broken main queue.
    const fs::path corrupt_state = root / "corrupt-state";
    fs::create_directories(corrupt_state);
    const std::string corrupt_bytes =
        "{\"schema_version\":1,\"entries\":[\n";
    write_file(corrupt_state / "install-reports.json", corrupt_bytes);
    const int corrupt_lock = ::open(
        (corrupt_state / "install-reports.lock").c_str(),
        O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(corrupt_lock >= 0);
    CHECK(flock(corrupt_lock, LOCK_EX | LOCK_NB) == 0);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    record_successful_install(corrupt_state, "corrupt-package");
    CHECK(flock(corrupt_lock, LOCK_UN) == 0);
    ::close(corrupt_lock);
    CHECK(staged_files(corrupt_state).size() == 1);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    flush_pending_reports(corrupt_state);
    CHECK(read_file(corrupt_state / "install-reports.json") == corrupt_bytes);
    CHECK(staged_files(corrupt_state).size() == 1);

    // Unrelated or partial files in the staging directory must be ignored and
    // preserved while valid staged events are still merged and removed.
    const fs::path unrelated_state = root / "unrelated-state";
    fs::create_directories(unrelated_state);
    const int unrelated_lock = ::open(
        (unrelated_state / "install-reports.lock").c_str(),
        O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(unrelated_lock >= 0);
    CHECK(flock(unrelated_lock, LOCK_EX | LOCK_NB) == 0);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    record_successful_install(unrelated_state, "valid-package");
    CHECK(flock(unrelated_lock, LOCK_UN) == 0);
    ::close(unrelated_lock);
    const fs::path unrelated_staged = unrelated_state / "install-reports.staged";
    write_file(unrelated_staged / "notes.txt", "keep");
    write_file(unrelated_staged / "partial-event.json.tmp.1.0", "{\"partial\":");
    write_file(unrelated_staged / "bad-event.json",
               "{\"schema_version\":1,\"entries\":[");
    CHECK(staged_files(unrelated_state).size() == 4);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    flush_pending_reports(unrelated_state);
    const json unrelated_queue = load_queue(unrelated_state);
    CHECK(unrelated_queue["entries"].size() == 1);
    CHECK(unrelated_queue["entries"][0]["package"] == "valid-package");
    CHECK(unrelated_queue["entries"][0]["endpoint"] == original_endpoint);
    CHECK(staged_files(unrelated_state).size() == 3);
    CHECK(read_file(unrelated_staged / "notes.txt") == "keep");
    CHECK(read_file(unrelated_staged / "partial-event.json.tmp.1.0") ==
          "{\"partial\":");
    CHECK(read_file(unrelated_staged / "bad-event.json") ==
          "{\"schema_version\":1,\"entries\":[");

    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

#ifdef APPSTORE_USE_LIBCURL
void async_nonblocking_case()
{
    using appstore::install_report::record_successful_install;
    using appstore::install_report::request_async_flush;
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 8) == 0);
    socklen_t length = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    const int port = ntohs(address.sin_port);

    char temp[] = "/tmp/appstore-install-report-async.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, "00001234abcdef01");
    const std::string endpoint =
        "https://localhost:" + std::to_string(port) + "/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    setenv("M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS", "0", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    record_successful_install(state, "slow-package");
    CHECK(load_queue(state)["entries"].size() == 1);
    const auto started = std::chrono::steady_clock::now();
    request_async_flush(state);
    const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(call_ms < 250);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool attempted = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const json queue = load_queue(state);
        if (!queue["entries"].empty() && queue["entries"][0]["attempts"].get<int>() >= 1) {
            attempted = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attempted);
    const json queue = load_queue(state);
    CHECK(queue["entries"].size() == 1);
    CHECK(queue["entries"][0]["package"] == "slow-package");
    const auto stop_started = std::chrono::steady_clock::now();
    appstore::install_report::shutdown_async_flush();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_started)
                             .count();
    CHECK(stop_ms < 500);
    close(listener);
    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    unsetenv("M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}
#endif

}  // namespace

int main()
{
    package_name_cases();
    report_url_cases();
    serial_cases();
    hash_and_payload_cases();
    status_cases();
    queue_cases();
    first_enqueue_lock_staging_cases();
#ifdef APPSTORE_USE_LIBCURL
    async_nonblocking_case();
#endif
    std::cout << "install report unit tests passed: " << checks << " checks\n";
    return 0;
}
