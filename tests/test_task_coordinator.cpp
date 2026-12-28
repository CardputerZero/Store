/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_task_coordinator.hpp"

TEST_CASE("task coordinator cancels catalog work and keeps registry operations and plan running")
{
    appstore_ui::AppStoreTaskCoordinator tasks;
    auto sync = tasks.sync().start({true});
    auto summary = tasks.summary().start({appstore::SortRule::Published});
    auto registries = tasks.registry_refresh().start({"fallback"});
    CHECK((sync && summary && registries));
    CHECK(tasks.sync().running());

    appstore_ui::RegistryOpRequest operation_request;
    operation_request.kind = appstore_ui::RegistryOpKind::SetRegion;
    operation_request.region = "CN";
    const std::vector<std::string> expected_registry_arguments{"--set-region", "CN"};
    CHECK(appstore_ui::AppStoreTaskCoordinator::registry_arguments(operation_request) ==
          expected_registry_arguments);
    auto operation = tasks.registry_operation().start(operation_request);
    auto plan = tasks.plan().start({"install", "app", appstore_ui::Screen::Detail});
    CHECK((operation && plan));

    tasks.cancel_catalog_work();
    CHECK(!tasks.sync().running());
    CHECK(!tasks.summary().running());
    CHECK(!tasks.registry_refresh().running());
    CHECK(tasks.registry_operation().running());
    CHECK(tasks.plan().running());
}
