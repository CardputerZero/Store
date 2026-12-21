/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

// Verifies UI-mode asynchronous reporting:
//  * native_backend_capture returns without waiting for report network I/O;
//  * the background worker attempts queued entries and can be shut down
//    promptly while a slow connection is in flight, preserving queue entries;
//  * no worker thread is started when reporting is disabled;
//  * harness modes drive the auto-retry/auto-drain scenarios from the Python
//    HTTPS fixture without any further summary/sync refresh.

#include "../main/backend/appstore_install_report.hpp"
#include "../main/backend/appstore_native.hpp"
#include "json.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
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
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    output.close();
    CHECK(output.good());
    chmod(path.c_str(), mode);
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

std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

json read_json(const fs::path &path)
{
    json value;
    CHECK(read_json_quiet(path, value));
    return value;
}

bool queue_empty(const fs::path &state)
{
    json queue;
    if (!read_json_quiet(state / "install-reports.json", queue)) return false;
    return queue.is_object() && queue.contains("entries") &&
           queue["entries"].is_array() && queue["entries"].empty();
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
        if (line.rfind("Threads:", 0) == 0) {
            return std::atoi(line.c_str() + 8);
        }
    }
    return -1;
}

void queue_lock_contention_case(const fs::path &root, const std::string &endpoint)
{
    using appstore::install_report::request_async_flush;
    const fs::path state = root / "locked-state";
    fs::create_directories(state);
    json queue = {{"schema_version", 1}, {"entries", json::array()}};
    queue["entries"].push_back(
        {{"id", "locked-entry"},
         {"device_hash",
          "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3"},
         {"package", "locked-package"},
         {"endpoint", endpoint},
         {"attempts", 0},
         {"next_attempt_at", 0}});
    const std::string queue_before = queue.dump(2) + "\n";
    write_text(state / "install-reports.json", queue_before);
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
    CHECK(read_file(state / "install-reports.json") == queue_before);
    flock(lock_fd, LOCK_UN);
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
                const bool result =
                    output.find("PACKAGE_RESULT") != std::string::npos;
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

}  // namespace

int main(int argc, char **argv)
{
    if (argc > 1) return harness_main(argc, argv);

    clear_proxy_environment();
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
    setenv("M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS", "0", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    const json pending = {
        {"schema_version", 2},
        {"transaction_id", "tx-ui-async"},
        {"action", "install"},
        {"app_id", "app-id"},
        {"package", "demo-package"},
        {"created_at", "2026-01-01T00:00:00+0000"},
        {"helper_completed", true},
        {"previously_installed", false},
        {"previous_version", ""},
        {"expected_package_version", "1.2.0"},
        {"deb_path", (cache / "downloads" / "demo.deb").string()},
        {"app_snapshot",
         {{"uuid", "app-id"},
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
    write_text(state / "pending-package.json", pending.dump(2) + "\n");

    appstore::native_backend_set_ui_context(true);
    int rc = -1;
    const auto started = std::chrono::steady_clock::now();
    const std::string output =
        appstore::native_backend_capture({"--finalize-package", "install", "app-id", "tx-ui-async"}, &rc);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(rc == 0);
    CHECK(output.find("PACKAGE_RESULT\tinstall\tapp-id\tdemo-package\t1.2.0") !=
          std::string::npos);
    CHECK(elapsed_ms < 500);
    CHECK(!fs::exists(state / "pending-package.json"));

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool attempted = false;
    while (std::chrono::steady_clock::now() < deadline) {
        json queue;
        if (read_json_quiet(state / "install-reports.json", queue) &&
            queue.contains("entries") && queue["entries"].is_array() &&
            !queue["entries"].empty() &&
            queue["entries"][0]["attempts"].get<int>() >= 1) {
            attempted = true;
            break;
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
    const json queue = read_json(state / "install-reports.json");
    CHECK(queue["entries"].size() == 1);
    CHECK(queue["entries"][0]["package"] == "demo-package");
    CHECK(queue["entries"][0]["id"].is_string() &&
          !queue["entries"][0]["id"].get<std::string>().empty());
    CHECK(queue["entries"][0]["device_hash"] ==
          "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3");
    CHECK(queue["entries"][0]["endpoint"] == endpoint);
    const int attempts_before = queue["entries"][0]["attempts"].get<int>();

    // Phase 2: change environment only after the worker has stopped, then
    // interrupt a slow connection on exit and verify the queue is preserved.
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "10", 1);
    appstore::install_report::request_async_flush(state);
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto slow_stop_started = std::chrono::steady_clock::now();
    appstore::native_backend_shutdown();
    const auto slow_stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - slow_stop_started)
                                  .count();
    CHECK(slow_stop_ms < 500);
    const json preserved = read_json(state / "install-reports.json");
    CHECK(preserved["entries"].size() == 1);
    CHECK(preserved["entries"][0]["package"] == "demo-package");
    CHECK(preserved["entries"][0]["attempts"] == attempts_before);

    // Queue lock contention: a matching pending queue is present while another
    // holder keeps install-reports.lock locked.  The worker must skip the cycle
    // without overwriting the queue, and shutdown must still join promptly.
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
    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    int summary_rc = -1;
    appstore::native_backend_capture({"--summary"}, &summary_rc);
    CHECK(summary_rc == 0);
    const int threads_after = thread_count();
    if (threads_before > 0 && threads_after > 0)
        CHECK(threads_after == threads_before);
    appstore::native_backend_shutdown();
    fs::remove_all(root, error);

    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    unsetenv("M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS");
    close(listener);
    std::cout << "native UI async report tests passed: " << checks << " checks\n";
    return 0;
}
