/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "detached_worker_launcher.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>

TEST_CASE("detached worker launcher runs the task and reports start and finish")
{
    std::atomic<int> starts{0};
    std::atomic<int> finishes{0};
    std::mutex mutex;
    std::condition_variable done;
    bool ran = false;
    appstore::DetachedWorkerLauncher workers(
        [&]() { ++starts; },
        [&]() {
            ++finishes;
            done.notify_one();
        });
    REQUIRE(workers.start([&]() {
        std::lock_guard<std::mutex> lock(mutex);
        ran = true;
    }) == 0);
    std::unique_lock<std::mutex> lock(mutex);
    done.wait(lock, [&]() { return finishes.load() == 1; });
    CHECK(ran);
    CHECK(starts.load() == 1);
}
