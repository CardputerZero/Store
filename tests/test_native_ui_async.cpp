/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

// Verifies UI-mode asynchronous reporting fallback and timer hand-off:
//  * native_backend_capture returns without waiting for report network I/O;
//  * the event is stored as an independent install-reports.d file;
//  * the background worker attempts queued entries and can be shut down
//    promptly while a slow connection is in flight, preserving the record;
//  * no worker thread is started when reporting is disabled;
//  * when the isolated user-systemd timer seam owns delivery, finalize only
//    notifies `systemctl --user --no-block restart appstore.timer` and does not
//    start a parallel UI sender;
//  * harness modes drive the auto-retry/auto-drain scenarios from the Python
//    HTTPS fixture without any further summary/sync refresh.

#include "../main/backend/appstore_install_report.hpp"
#include "../main/backend/appstore_native.hpp"
#include "json.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

int checks = 0;
constexpr const char *kDemoUuid =
    "a0d1f132-016d-54f3-9a46-9eda6c93fb0a";
constexpr const char *kFutureUuid =
    "6d8f3b2c-4a71-4e95-8c02-1f5a7d9e3b64";
#define CHECK(condition)                                                                      \
    do {                                                                                      \
        ++checks;                                                                             \
        if (!(condition)) {                                                                   \
            std::cerr << "FAIL " << __LINE__ << ": " #condition "\n";                         \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

void write_text(const fs::path &path, const std::string &value, mode_t mode = 0644)
{
    if (!path.parent_path().empty()) fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    output.close();
    CHECK(output.good());
    chmod(path.c_str(), mode);
}

std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

std::vector<std::string> read_log_lines(const fs::path &path)
{
    std::vector<std::string> lines;
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

bool read_json_quiet(const fs::path &path, json &value)
{
    std::ifstream input(path);
    if (!input) return false;
    try {
        input >> value;
        return true;
    } catch (...) {
        return false;
    }
}

json read_json(const fs::path &path)
{
    json value;
    CHECK(read_json_quiet(path, value));
    return value;
}

fs::path queue_dir(const fs::path &state)
{
    return state / "install-reports.d";
}

std::vector<fs::path> record_files(const fs::path &state)
{
    std::vector<fs::path> files;
    const fs::path dir = queue_dir(state);
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return files;
    for (const auto &item : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code fec;
        const std::string name = item.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        if (item.is_regular_file(fec) && !fec) files.push_back(item.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

json record_entry(const fs::path &path)
{
    const json root = read_json(path);
    CHECK(root["entries"].is_array());
    CHECK(root["entries"].size() == 1);
    return root["entries"][0];
}

bool queue_empty(const fs::path &state)
{
    return record_files(state).empty();
}

bool wait_queue_empty(const fs::path &state, std::chrono::seconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (queue_empty(state)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return queue_empty(state);
}

void clear_proxy_environment()
{
    for (const char *name : {"http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY",
                             "HTTPS_PROXY", "ALL_PROXY"})
        unsetenv(name);
    setenv("NO_PROXY", "localhost,127.0.0.1", 1);
    setenv("no_proxy", "localhost,127.0.0.1", 1);
}

int thread_count()
{
    std::ifstream input("/proc/self/status");
    std::string line;
    while (std::getline(input, line)) {
        if (line.rfind("Threads:", 0) == 0) return std::atoi(line.c_str() + 8);
    }
    return -1;
}

void write_single_record(const fs::path &state, const std::string &id, const json &entry)
{
    const fs::path path = queue_dir(state) / (id + ".json");
    write_text(path,
               json({{"schema_version", 1}, {"entries", json::array({entry})}}).dump(2) +
                   "\n",
               0600);
}

void queue_lock_contention_case(const fs::path &root, const std::string &endpoint)
{
    using appstore::install_report::request_async_flush;
    const fs::path state = root / "locked-state";
    fs::create_directories(state);
    const json entry = {{"id", "locked-entry"},
                        {"device_hash",
                         "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3"},
                        {"package", "locked-package"},
                        {"endpoint", endpoint},
                        {"attempts", 0},
                        {"next_attempt_at", 0},
                        {"hash_version", 1}};
    write_single_record(state, "locked-entry", entry);
    const fs::path record_path = queue_dir(state) / "locked-entry.json";
    const std::string record_before = read_file(record_path);
    const int lock_fd = ::open((state / "install-reports.lock").c_str(),
                               O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(lock_fd >= 0);
    CHECK(flock(lock_fd, LOCK_EX | LOCK_NB) == 0);
    request_async_flush(state);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto stop_started = std::chrono::steady_clock::now();
    appstore::native_backend_shutdown();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_started)
                             .count();
    CHECK(stop_ms < 500);
    CHECK(read_file(record_path) == record_before);
    CHECK(record_files(state).size() == 1);
    CHECK(flock(lock_fd, LOCK_UN) == 0);
    ::close(lock_fd);
}

int harness_main(int argc, char **argv)
{
    appstore::native_backend_set_ui_context(true);
    if (std::string(argv[1]) == "--ui-test-driver") {
        if (argc < 3) return 2;
        const fs::path default_state(argv[2]);
        std::string line;
        while (std::getline(std::cin, line)) {
            while (!line.empty() &&
                   (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
                line.pop_back();
            size_t begin = 0;
            while (begin < line.size() && line[begin] == ' ') ++begin;
            line.erase(0, begin);
            if (line.empty()) continue;
            std::istringstream input(line);
            std::string command;
            input >> command;
            if (command == "request") {
                fs::path state = default_state;
                std::string configured;
                if (input >> configured) state = fs::path(configured);
                appstore::install_report::request_async_flush(state);
                std::cout << "OK request\n" << std::flush;
            } else if (command == "finalize") {
                std::string action, app_id, tx;
                if (!(input >> action >> app_id >> tx)) {
                    std::cout << "ERR finalize args\n" << std::flush;
                    continue;
                }
                int rc = -1;
                const auto started = std::chrono::steady_clock::now();
                const std::string output = appstore::native_backend_capture(
                    {"--finalize-package", action, app_id, tx}, &rc);
                const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - started)
                                            .count();
                const bool result = output.find("PACKAGE_RESULT") != std::string::npos;
                std::cout << "OK finalize rc=" << rc
                          << " result=" << (result ? 1 : 0)
                          << " elapsed_ms=" << elapsed_ms << "\n"
                          << std::flush;
            } else if (command == "summary") {
                int rc = -1;
                const std::string output = appstore::native_backend_capture({"--summary"}, &rc);
                std::cout << "OK summary rc=" << rc << " bytes=" << output.size() << "\n"
                          << std::flush;
            } else if (command == "shutdown") {
                const auto started = std::chrono::steady_clock::now();
                appstore::native_backend_shutdown();
                const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - started)
                                         .count();
                std::cout << "OK shutdown stop_ms=" << stop_ms << "\n" << std::flush;
            } else if (command == "quit") {
                appstore::native_backend_shutdown();
                std::cout << "OK quit\n" << std::flush;
                break;
            } else {
                std::cout << "ERR unknown\n" << std::flush;
            }
        }
        appstore::native_backend_shutdown();
        return 0;
    }
    if (std::string(argv[1]) == "--ui-retry-finalize") {
        if (argc < 3) return 2;
        std::vector<std::string> args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        int rc = -1;
        const std::string output = appstore::native_backend_capture(args, &rc);
        if (rc != 0 || output.find("PACKAGE_RESULT") == std::string::npos) {
            std::cerr << "finalize failed rc=" << rc << "\n";
            appstore::native_backend_shutdown();
            return 1;
        }
        const char *state_dir = std::getenv("M5APPSTORE_STATE_DIR");
        if (!state_dir || !state_dir[0]) {
            appstore::native_backend_shutdown();
            return 1;
        }
        const bool drained = wait_queue_empty(fs::path(state_dir), std::chrono::seconds(12));
        const auto stop_started = std::chrono::steady_clock::now();
        appstore::native_backend_shutdown();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_started)
                                 .count();
        if (!drained || stop_ms >= 1000) {
            std::cerr << "ui retry harness failed: drained=" << drained
                      << " stop_ms=" << stop_ms << "\n";
            return 1;
        }
        return 0;
    }
    if (std::string(argv[1]) == "--ui-auto-drain") {
        if (argc < 3) return 2;
        const fs::path state_dir(argv[2]);
        appstore::install_report::request_async_flush(state_dir);
        const bool drained = wait_queue_empty(state_dir, std::chrono::seconds(12));
        const auto stop_started = std::chrono::steady_clock::now();
        appstore::native_backend_shutdown();
        const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - stop_started)
                                 .count();
        if (!drained || stop_ms >= 1000) {
            std::cerr << "ui drain harness failed: drained=" << drained
                      << " stop_ms=" << stop_ms << "\n";
            return 1;
        }
        return 0;
    }
    return 2;
}

json make_pending(const std::string &tx, const fs::path &cache)
{
    return {
        {"schema_version", 2},
        {"transaction_id", tx},
        {"action", "install"},
        {"app_id", kDemoUuid},
        {"package", "demo-package"},
        {"created_at", "2026-01-01T00:00:00+0000"},
        {"helper_completed", true},
        {"previously_installed", false},
        {"previous_version", ""},
        {"expected_package_version", "1.2.0"},
        {"deb_path", (cache / "downloads" / "demo.deb").string()},
        {"app_snapshot",
         {{"uuid", kDemoUuid},
          {"share_code", "demo"},
          {"title", "Demo"},
          {"version", "1.2.0"},
          {"download",
           {{"type", "deb"},
            {"package", "demo-package"},
            {"url", "https://example.invalid/demo.deb"},
            {"md5", std::string(32, '0')}}},
          {"app", {{"applaunch", {{"desktop_entry", "applications/demo.desktop"},
                                   {"exec", "/usr/bin/demo-package"}}}}}}},
    };
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1) return harness_main(argc, argv);

    clear_proxy_environment();
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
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

    const char *tmp_env = std::getenv("TMPDIR");
    std::string tmp_base = tmp_env && tmp_env[0] ? tmp_env : "/tmp";
    while (tmp_base.size() > 1 && tmp_base.back() == '/') tmp_base.pop_back();
    std::string temp_template = tmp_base + "/appstore-ui-async-test.XXXXXX";
    std::vector<char> temp(temp_template.begin(), temp_template.end());
    temp.push_back('\0');
    char *created = mkdtemp(temp.data());
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path bin = root / "bin";
    const fs::path state = root / "state";
    const fs::path cache = root / "cache";
    const fs::path app_root = root / "app-root";
    fs::create_directories(bin);
    fs::create_directories(cache);
    fs::create_directories(app_root / "applications");
    write_text(bin / "dpkg-query",
               "#!/bin/sh\n"
               "if [ \"$1\" = -L ]; then\n"
               "    printf '/usr/bin/demo-package\\n'\n"
               "    exit 0\n"
               "fi\n"
               "printf 'ii \\t1.2.0\\n'\n",
               0755);
    const fs::path serial_file = root / "fake-serial";
    write_text(serial_file, "00001234abcdef01");
    const std::string endpoint =
        "https://localhost:" + std::to_string(port) + "/v1/installations";
    const std::string path_value = std::string(bin.c_str()) + ":" +
                                   (std::getenv("PATH") ? std::getenv("PATH") : "");
    setenv("PATH", path_value.c_str(), 1);
    setenv("M5APPSTORE_STATE_DIR", state.c_str(), 1);
    setenv("M5APPSTORE_CACHE_DIR", cache.c_str(), 1);
    setenv("M5APPSTORE_APP_ROOT", app_root.c_str(), 1);
    setenv("M5APPSTORE_LOCALE", "en", 1);
    setenv("M5APPSTORE_HTTP_TRANSPORT", "curl", 1);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");

    write_text(state / "pending-package.json",
               make_pending("tx-ui-async", cache).dump(2) + "\n");

    appstore::native_backend_set_ui_context(true);
    int rc = -1;
    const auto started = std::chrono::steady_clock::now();
    const std::string output =
        appstore::native_backend_capture(
            {"--finalize-package", "install", kDemoUuid, "tx-ui-async"}, &rc);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(rc == 0);
    CHECK(output.find(std::string("PACKAGE_RESULT\tinstall\t") + kDemoUuid +
                      "\tdemo-package\t1.2.0") !=
          std::string::npos);
    CHECK(elapsed_ms < 500);
    CHECK(!fs::exists(state / "pending-package.json"));
    CHECK(!fs::exists(state / "install-reports.json"));
    CHECK(record_files(state).size() == 1);
    CHECK(record_files(state)[0].filename().string() ==
          std::string(kDemoUuid) + ".json");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool attempted = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto files = record_files(state);
        if (files.size() == 1) {
            const json entry = record_entry(files[0]);
            if (entry["attempts"].get<int>() >= 1) {
                attempted = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attempted);
    const auto stop_started = std::chrono::steady_clock::now();
    appstore::native_backend_shutdown();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_started)
                             .count();
    CHECK(stop_ms < 500);
    auto files = record_files(state);
    CHECK(files.size() == 1);
    json entry = record_entry(files[0]);
    CHECK(entry.size() == 8);
    CHECK(entry["package"] == "demo-package");
    CHECK(entry["id"] == kDemoUuid);
    CHECK(entry["uuid"] == kDemoUuid);
    CHECK(entry["device_hash"] ==
          "1cd3d7eabbf932632fa33dad1171eb2be51dbd961ae52276e5d43e67b5253027");
    CHECK(entry["hash_version"] == 1);
    CHECK(entry["endpoint"] == endpoint);
    struct stat mode_info {};
    CHECK(stat(files[0].c_str(), &mode_info) == 0);
    CHECK((mode_info.st_mode & 0777) == 0600);
    CHECK(read_file(files[0]).find("00001234abcdef01") == std::string::npos);
    const int attempts_before = entry["attempts"].get<int>();

    // Phase 2: change environment only after the worker has stopped, then
    // interrupt a slow connection on exit and verify the record is preserved.
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "10", 1);
    appstore::install_report::request_async_flush(state);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto slow_stop_started = std::chrono::steady_clock::now();
    appstore::native_backend_shutdown();
    const auto slow_stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - slow_stop_started)
                                  .count();
    CHECK(slow_stop_ms < 500);
    files = record_files(state);
    CHECK(files.size() == 1);
    const json preserved = record_entry(files[0]);
    CHECK(preserved["package"] == "demo-package");
    CHECK(preserved["uuid"] == kDemoUuid);
    CHECK(preserved["attempts"] == attempts_before);

    // Queue lock contention: a matching pending record is present while
    // another holder keeps install-reports.lock locked.  The worker must skip
    // the cycle without overwriting the record and shutdown must join promptly.
    queue_lock_contention_case(root, endpoint);

    // Remove the temp tree only after the worker is joined. A lingering worker
    // would write its state back into the deleted directory.
    std::error_code error;
    fs::remove_all(root, error);
    CHECK(!error);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(!fs::exists(root));

    // Disabled reporting must not start a worker thread.
    const int threads_before = thread_count();
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    int summary_rc = -1;
    appstore::native_backend_capture({"--summary"}, &summary_rc);
    CHECK(summary_rc == 0);
    const int threads_after = thread_count();
    if (threads_before > 0 && threads_after > 0)
        CHECK(threads_after == threads_before);
    appstore::native_backend_shutdown();
    fs::remove_all(root, error);

    // Isolated timer seam: finalize persists first, notifies the fake user
    // systemctl with fixed argv, and starts no parallel UI worker.
    const fs::path timer_root = fs::path(created) / "timer-case";
    const fs::path timer_state = timer_root / "state";
    const fs::path timer_cache = timer_root / "cache";
    const fs::path timer_app_root = timer_root / "app-root";
    const fs::path timer_bin = timer_root / "bin";
    const fs::path timer_log = timer_root / "systemctl.log";
    fs::create_directories(timer_state);
    fs::create_directories(timer_cache);
    fs::create_directories(timer_app_root / "applications");
    fs::create_directories(timer_bin);
    write_text(timer_bin / "dpkg-query",
               "#!/bin/sh\n"
               "if [ \"$1\" = -L ]; then\n"
               "    printf '/usr/bin/demo-package\\n'\n"
               "    exit 0\n"
               "fi\n"
               "printf 'ii \\t1.2.0\\n'\n",
               0755);
    const std::string timer_path_value = std::string(timer_bin.c_str()) + ":" +
                                          (std::getenv("PATH") ? std::getenv("PATH") : "");
    setenv("PATH", timer_path_value.c_str(), 1);
    const fs::path fake_systemctl = timer_root / "fake-systemctl";
    write_text(fake_systemctl,
               "#!/bin/sh\n"
               "printf '%s\\n' \"$*\" >> '" +
                   timer_log.string() +
                   "'\n"
                   "exit 0\n",
               0755);
    setenv("M5APPSTORE_STATE_DIR", timer_state.c_str(), 1);
    setenv("M5APPSTORE_CACHE_DIR", timer_cache.c_str(), 1);
    setenv("M5APPSTORE_APP_ROOT", timer_app_root.c_str(), 1);
    const fs::path timer_serial = timer_root / "fake-serial";
    write_text(timer_serial, "00001234abcdef01");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", timer_serial.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL", fake_systemctl.c_str(), 1);
    write_text(timer_state / "pending-package.json",
               make_pending("tx-ui-timer", timer_cache).dump(2) + "\n");
    const int threads_before_timer = thread_count();
    int timer_rc = -1;
    const auto timer_started = std::chrono::steady_clock::now();
    const std::string timer_output = appstore::native_backend_capture(
        {"--finalize-package", "install", kDemoUuid, "tx-ui-timer"}, &timer_rc);
    const auto timer_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - timer_started)
                                      .count();
    CHECK(timer_rc == 0);
    CHECK(timer_output.find(std::string("PACKAGE_RESULT\tinstall\t") + kDemoUuid +
                            "\tdemo-package\t1.2.0") !=
          std::string::npos);
    CHECK(timer_elapsed_ms < 500);
    CHECK(record_files(timer_state).size() == 1);
    CHECK(record_files(timer_state)[0].filename().string() ==
          std::string(kDemoUuid) + ".json");
    std::ifstream timer_log_input(timer_log);
    std::string timer_line;
    CHECK(std::getline(timer_log_input, timer_line));
    CHECK(timer_line == "--user --no-block restart appstore.timer");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const json timer_entry =
        record_entry(record_files(timer_state)[0]);
    CHECK(timer_entry["attempts"] == 0);
    CHECK(timer_entry["id"] == kDemoUuid && timer_entry["uuid"] == kDemoUuid);
    const int threads_after_timer = thread_count();
    if (threads_before_timer > 0 && threads_after_timer > 0)
        CHECK(threads_after_timer == threads_before_timer);

    // Timer-owned refresh with an empty queue must not invoke systemctl (no
    // extra empty tick).  A refresh that only sees a future backoff deadline
    // uses start rather than restart so an already-active timer is not reset
    // and the existing retry task is not delayed.
    const fs::path empty_state = timer_root / "empty-state";
    fs::create_directories(queue_dir(empty_state));
    const std::size_t lines_before_empty = read_log_lines(timer_log).size();
    setenv("M5APPSTORE_STATE_DIR", empty_state.c_str(), 1);
    int empty_summary_rc = -1;
    appstore::native_backend_capture({"--summary"}, &empty_summary_rc);
    CHECK(empty_summary_rc == 0);
    CHECK(read_log_lines(timer_log).size() == lines_before_empty);

    const fs::path future_state = timer_root / "future-state";
    const json future_entry = {
        {"id", kFutureUuid},
        {"uuid", kFutureUuid},
        {"device_hash",
         "1cd3d7eabbf932632fa33dad1171eb2be51dbd961ae52276e5d43e67b5253027"},
        {"package", "future-timer-package"},
        {"endpoint", endpoint},
        {"attempts", 1},
        {"next_attempt_at", 4102444800LL},
        {"hash_version", 1}};
    write_single_record(future_state, kFutureUuid, future_entry);
    const fs::path future_record =
        queue_dir(future_state) / (std::string(kFutureUuid) + ".json");
    const std::string future_before = read_file(future_record);
    const std::size_t lines_before_future = read_log_lines(timer_log).size();
    setenv("M5APPSTORE_STATE_DIR", future_state.c_str(), 1);
    int future_summary_rc = -1;
    appstore::native_backend_capture({"--summary"}, &future_summary_rc);
    CHECK(future_summary_rc == 0);
    const std::vector<std::string> future_lines = read_log_lines(timer_log);
    CHECK(future_lines.size() == lines_before_future + 1);
    CHECK(future_lines.back() == "--user --no-block start appstore.timer");
    CHECK(read_file(future_record) == future_before);
    setenv("M5APPSTORE_STATE_DIR", timer_state.c_str(), 1);
    appstore::native_backend_shutdown();
    fs::remove_all(root, error);

    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    close(listener);
    std::cout << "native UI async report tests passed: " << checks << " checks\n";
    return 0;
}
