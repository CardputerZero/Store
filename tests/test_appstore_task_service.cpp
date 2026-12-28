/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_task_service.hpp"

#include <condition_variable>
#include <iostream>
#include <mutex>

TEST_CASE("AppStoreTaskService runs summary/sync/package-status/plan/screenshots end to end")
{
    appstore_ui::AppStoreTaskCoordinator tasks;
    std::mutex mutex;
    std::condition_variable done;
    int finished = 0;
    appstore::DetachedWorkerLauncher workers({}, [&]() {
        std::lock_guard<std::mutex> lock(mutex);
        ++finished;
        done.notify_one();
    });
    appstore_ui::AppStoreTaskService service(tasks, workers,
        [](const std::vector<std::string> &args, int *rc) {
            *rc = 0;
            if (args == std::vector<std::string>({"--sync"}))
                return std::string("SYNC\t1\n");
            if (args == std::vector<std::string>({"--fetch-screenshots", "app-id"}))
                return std::string("SCREENSHOT\tapp-id\t/tmp/shot.png\n");
            CHECK(args == std::vector<std::string>({"--plan", "app-id"}));
            return std::string("PLAN\n");
        });
    auto wait_for_worker = [&](int expected) {
        std::unique_lock<std::mutex> lock(mutex);
        done.wait(lock, [&]() { return finished >= expected; });
    };

    REQUIRE(service.request_summary(appstore::SortRule::Published,
        [](appstore::SortRule rule) {
            appstore::SummaryData result;
            result.repo_status = rule == appstore::SortRule::Published ? "new" : "wrong";
            return result;
        }, appstore_ui::SummaryPurpose::StartupCatalog) ==
        appstore_ui::TaskStartResult::Started);
    wait_for_worker(1);
    appstore_ui::SummaryRequest summary_request;
    appstore::SummaryData summary;
    CHECK(tasks.summary().take_result(summary_request, summary));
    CHECK(summary.repo_status == "new");
    CHECK(summary_request.purpose == appstore_ui::SummaryPurpose::StartupCatalog);

    REQUIRE(service.start_sync(true) == appstore_ui::TaskStartResult::Started);
    wait_for_worker(2);
    appstore_ui::SyncRequest sync_request;
    std::string sync_output;
    CHECK(tasks.sync().take_result(sync_request, sync_output));
    CHECK((sync_request.refresh_registries_after && sync_output == "SYNC\t1\n"));

    REQUIRE(service.request_package_status([]() {
               appstore::SummaryData status;
               status.package_status_only = true;
               status.package_status_valid = true;
               status.package_running = true;
               return status;
           }) == appstore_ui::TaskStartResult::Started);
    wait_for_worker(3);
    appstore_ui::PackageStatusRequest status_request;
    appstore::SummaryData status;
    CHECK(service.take_package_status(status_request, status));
    CHECK((status.package_status_only && status.package_status_valid && status.package_running));

    REQUIRE(service.start_plan("install", "app-id", appstore_ui::Screen::Detail) ==
           appstore_ui::TaskStartResult::Started);
    wait_for_worker(4);
    appstore_ui::PlanRequest plan_request;
    appstore_ui::PlanResult plan_result;
    CHECK(tasks.plan().take_result(plan_request, plan_result));
    CHECK((plan_request.app_id == "app-id" && plan_result.rc == 0));

    REQUIRE(service.start_screenshots("app-id") == appstore_ui::TaskStartResult::Started);
    wait_for_worker(5);
    appstore_ui::ScreenshotRequest screenshot_request;
    appstore_ui::ScreenshotResult screenshot_result;
    CHECK(service.take_screenshots(screenshot_request, screenshot_result));
    CHECK((screenshot_request.app_id == "app-id" && screenshot_result.rc == 0));
    CHECK(screenshot_result.output.find("/tmp/shot.png") != std::string::npos);

    std::cout << "appstore task service tests passed\n";
}
