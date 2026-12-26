/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "sync_controller.hpp"

#include <condition_variable>
#include <mutex>

namespace appstore {

std::string one_line(std::string value, size_t max_len)
{
    if (value.size() > max_len) value.resize(max_len);
    return value;
}

std::string sync_status_message(const std::string &output)
{
    return output.find("ERROR") == std::string::npos ? "Catalog synced" : "";
}

} // namespace appstore

TEST_CASE("sync controller handles startup sync, failures and cancellation")
{
    using namespace appstore_ui;
    AppStoreTaskCoordinator coordinator;
    std::mutex mutex;
    std::condition_variable worker_done;
    std::condition_variable release_worker;
    int finished = 0;
    bool release_first = false;
    appstore::DetachedWorkerLauncher workers({}, [&]() {
        std::lock_guard<std::mutex> lock(mutex);
        ++finished;
        worker_done.notify_all();
    });
    int backend_calls = 0;
    std::mutex backend_args_mutex;
    int checked_backend_calls = 0;
    bool backend_args_valid = true;
    AppStoreTaskService tasks(coordinator, workers,
        [&](const std::vector<std::string> &args, int *rc) {
            {
                std::lock_guard<std::mutex> lock(backend_args_mutex);
                if (args != std::vector<std::string>({"--sync"})) backend_args_valid = false;
                ++checked_backend_calls;
            }
            const int call = ++backend_calls;
            if (call == 1) {
                std::unique_lock<std::mutex> lock(mutex);
                release_worker.wait(lock, [&]() { return release_first; });
            }
            *rc = call >= 4 ? 1 : 0;
            if (call == 3) return std::string("SYNC\t0\t1\t1\t26\tUsing cached catalog\n");
            if (call == 4) return std::string("SYNC\t0\t0\t1\t0\tRegistry unavailable\n");
            if (call == 5) return std::string("ERROR\tWi-Fi unavailable\n");
            return std::string("SYNC\t1\t0\t0\t26\tCatalog synced\n");
        });
    AppStoreSessionState session;
    int summaries = 0;
    SummaryPurpose last_summary_purpose = SummaryPurpose::Regular;
    int registry_refreshes = 0;
    int renders = 0;
    int cancels = 0;
    SyncController controller(
        session, tasks,
        {[]() {
             appstore::SyncStatus status;
             status.running = true;
             status.phase = "download";
             status.detail = "Downloading catalog";
             status.percent = 40;
             return status;
         },
         [&]() { ++cancels; return true; },
         []() { return false; },
         [&](SummaryPurpose purpose) {
             ++summaries;
             last_summary_purpose = purpose;
         },
         [&]() { ++registry_refreshes; },
         [&]() { ++renders; },
         []() { return true; }});

    auto wait_for = [&](int expected) {
        std::unique_lock<std::mutex> lock(mutex);
        worker_done.wait(lock, [&]() { return finished >= expected; });
    };

    controller.initialize_startup("https://registry.example");
    CHECK((session.screen == Screen::StartupSync && session.sync.startup_active));
    controller.start(false, 100);
    CHECK(controller.running());
    controller.poll(200, 200);
    CHECK(session.sync.status.phase == "download");
    CHECK(session.sync.animation_phase == 1);
    CHECK(renders >= 1);
    {
        std::lock_guard<std::mutex> lock(mutex);
        release_first = true;
    }
    release_worker.notify_all();
    wait_for(1);
    controller.poll(400, 200);
    CHECK((session.screen == Screen::StartupSync && session.sync.startup_active));
    CHECK(session.sync.status.phase == "catalog");
    CHECK(session.sync.status.detail == "Preparing app catalog...");
    CHECK(session.sync.status.percent == -1);
    CHECK(session.status.value() == "Catalog synced");
    CHECK((summaries == 1 && last_summary_purpose == SummaryPurpose::StartupCatalog &&
           registry_refreshes == 1));

    session.sync.startup_active = false;
    session.screen = Screen::Home;

    controller.start(true, 500);
    wait_for(2);
    controller.poll(600, 200);
    CHECK((summaries == 2 && registry_refreshes == 2));

    controller.initialize_startup("https://registry.example");
    controller.start(false, 700);
    wait_for(3);
    controller.poll(800, 200);
    CHECK((session.screen == Screen::StartupSync && session.sync.startup_active &&
           session.sync.startup_failed));
    CHECK(session.sync.failure_focus == 0);
    CHECK(summaries == 2);
    session.sync.startup_active = false;
    session.screen = Screen::Home;

    controller.initialize_startup("https://registry.example");
    controller.start(false, 900);
    wait_for(4);
    controller.poll(1000, 200);
    CHECK(session.screen == Screen::StartupSync);
    CHECK((session.sync.startup_failed && session.sync.startup_active));
    CHECK(session.error.title == "Cannot Connect to Store");
    CHECK(summaries == 2);
    session.sync.startup_active = false;
    session.screen = Screen::Home;

    controller.initialize_startup("https://registry.example");
    controller.start(false, 1100);
    wait_for(5);
    controller.poll(1200, 200);
    CHECK((session.screen == Screen::StartupSync && session.sync.startup_active &&
           session.sync.startup_failed));
    CHECK((session.error.message == "Wi-Fi unavailable" && session.error.detail.empty()));
    CHECK(summaries == 2);

    CHECK(registry_refreshes == 5);
    CHECK((controller.cancel() && cancels == 1));
    std::lock_guard<std::mutex> lock(backend_args_mutex);
    CHECK(checked_backend_calls == 5);
    CHECK(backend_args_valid);
}
