/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_refresh_coordinator.hpp"

#include <string>
#include <vector>

TEST_CASE("AppStoreRefreshCoordinator::poll dispatches dependencies in order")
{
    using namespace appstore_ui;
    std::vector<std::string> calls;
    int renders = 0;
    AppStoreRefreshCoordinator coordinator(
        {[&](uint32_t now) { CHECK(now == 1234); calls.push_back("battery"); },
         [&](uint32_t now) { CHECK(now == 1234); calls.push_back("region"); return true; },
         [&]() { calls.push_back("registry-refresh"); return false; },
         [&]() { calls.push_back("registry-operation"); return true; },
         [&]() { calls.push_back("plan"); return false; },
         [&]() { calls.push_back("summary"); return true; },
         [&]() { calls.push_back("package-status"); return true; },
         [&](uint32_t now) { CHECK(now == 1234); calls.push_back("status"); return true; },
         [&](uint32_t now) { CHECK(now == 1234); calls.push_back("top-status"); return false; },
         [&](uint32_t now) { CHECK(now == 1234); calls.push_back("screenshot"); return true; },
         [&]() { ++renders; }});

    const RefreshPollResult result = coordinator.poll(1234);
    CHECK(result.region_debounce);
    CHECK(!result.registry_refresh);
    CHECK(result.registry_operation);
    CHECK(!result.plan);
    CHECK((result.summary && result.package_status && result.status_timeout && result.screenshot_overlay));
    CHECK((!result.top_status && result.any()));
    CHECK(renders == 6);
    CHECK(calls == std::vector<std::string>({
        "battery", "region", "registry-refresh", "registry-operation", "plan",
        "summary", "package-status", "status", "top-status", "screenshot"}));

    AppStoreRefreshCoordinator idle({});
    const RefreshPollResult idle_result = idle.poll(9);
    CHECK(!idle_result.any());
}
