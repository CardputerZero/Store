/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "registry_controller.hpp"

#include <condition_variable>
#include <mutex>

namespace appstore {

std::string one_line(std::string value, size_t max_len)
{
    if (value.size() > max_len) value.resize(max_len);
    return value;
}

std::string backend_error_message(const std::string &output) { return output; }

} // namespace appstore

TEST_CASE("registry controller: open, select region, refresh")
{
    using namespace appstore_ui;
    AppStoreTaskCoordinator coordinator;
    std::mutex mutex;
    std::condition_variable done;
    int finished = 0;
    appstore::DetachedWorkerLauncher workers({}, [&]() {
        std::lock_guard<std::mutex> lock(mutex);
        ++finished;
        done.notify_all();
    });
    int backend_calls = 0;
    AppStoreTaskService tasks(coordinator, workers,
        [&](const std::vector<std::string> &args, int *rc) {
            ++backend_calls;
            *rc = 0;
            if (!args.empty() && args[0] == "--set-region")
                return std::string("REGION\tCN\tChina\thttps://cn.example/registry.json\tCN\n");
            return std::string{};
        });
    AppStoreSessionState session;
    PackageJobState package_job;
    int saved = 0;
    int summaries = 0;
    int syncs = 0;
    int stops = 0;
    RegistryController controller(
        session, tasks, package_job,
        {[](const std::string &fallback) {
             appstore::RegistryData data;
             data.region.code = "auto";
             data.region.label = "Auto";
             data.region.registry_url = fallback;
             data.entries.push_back({fallback, "Built in", "ok", "1", "", "", "default", true, true});
             return data;
         },
         []() { return false; },
         [&]() { ++saved; },
         [&]() { ++summaries; },
         [&](bool refresh) { if (refresh) ++syncs; },
         [&]() { ++stops; }});

    auto wait_for = [&](int expected) {
        std::unique_lock<std::mutex> lock(mutex);
        done.wait(lock, [&]() { return finished >= expected; });
    };

    controller.open();
    CHECK((session.screen == Screen::Registry && session.registry_loading));
    wait_for(1);
    CHECK(controller.poll_refresh());
    CHECK(!session.registry_loading);
    CHECK((session.registry.active_region() == "default" && saved == 1));

    controller.select_region("CN", 100);
    CHECK(session.registry.region_code() == "CN");
    CHECK(session.registry.region_commit_pending());
    CHECK(stops == 1);
    CHECK(!controller.poll_region_debounce(2099, 2000));
    CHECK(controller.poll_region_debounce(2100, 2000));
    wait_for(2);
    CHECK(controller.poll_operation());
    CHECK(session.registry.region_label() == "China");
    CHECK((saved == 2 && summaries == 1 && syncs == 1 && backend_calls == 1));
    CHECK(session.registry.registry_url() == appstore::SharedRegistryStore::kChinaRegistryUrl);

    controller.request_refresh();
    wait_for(3);
    CHECK(controller.poll_refresh());
    CHECK(saved == 3);
    controller.select_region("auto", 2200);
    CHECK(session.registry.active_region() == "default");
    CHECK(!controller.poll_region_debounce(4199, 2000));
}
