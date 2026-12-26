/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_lifecycle.hpp"

#include <string>

TEST_CASE("appstore_lifecycle")
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    PackageJobState job;
    ExitController exit;
    uint32_t now = 300;
    std::string calls;
    int finish_calls = 0;
    int prepare_cancels = 0;
    AppStoreLifecycle lifecycle(
        session, job, exit,
        {[&](int argc, char **) { CHECK(argc == 2); calls += 'C'; },
         [&]() { calls += 'R'; }, [&]() { calls += 'S'; },
         [&]() { calls += 'I'; }, [&]() { calls += 'V'; },
         [&]() { calls += 'G'; }, [&]() { calls += 'T'; },
         [&]() { calls += 'Q'; }, [&]() { calls += 'Y'; },
         [&]() { calls += 't'; }, [&]() { calls += 'O'; },
         [&]() { calls += 'B'; }, [&]() { calls += 'X'; },
         []() { return false; }, []() { return true; },
         [&]() { ++prepare_cancels; return true; },
         [&](const std::string &, int) { ++finish_calls; },
         [&]() { return now; }});

    char arg0[] = "app";
    char *argv[] = {arg0, nullptr};
    lifecycle.initialize(2, argv);
    CHECK((calls == "RCSIVGV TQYV" || calls == "RCSIVGVTQYV"));
    const std::string initialized_calls = calls;
    lifecycle.initialize(2, argv);
    CHECK(calls == initialized_calls);
    lifecycle.deinitialize();
    CHECK(calls.substr(calls.size() - 4) == "tOBX");
    lifecycle.deinitialize();

    exit.request();
    CHECK(lifecycle.should_quit());

    ExitController prepare_exit;
    prepare_exit.request();
    PackageJobState prepare_job;
    prepare_job.running = true;
    prepare_job.phase = PackageJobPhase::Prepare;
    AppStoreLifecycle prepare_lifecycle(
        session, prepare_job, prepare_exit,
        {{}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},
         []() { return false; }, []() { return true; },
         [&]() { ++prepare_cancels; return true; }, {}, [&]() { return now; }});
    CHECK(!prepare_lifecycle.should_quit());
    CHECK(prepare_cancels == 1);
    CHECK(prepare_exit.job_cancel_sent());

    ExitController sudo_exit;
    sudo_exit.request();
    PackageJobState sudo_job;
    sudo_job.running = true;
    sudo_job.phase = PackageJobPhase::Sudo;
    sudo_job.sudo_request_id = 42;
    AppStoreLifecycle sudo_lifecycle(
        session, sudo_job, sudo_exit,
        {{}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},
         []() { return false; }, []() { return true; }, {}, {}, [&]() { return now; }});
    CHECK(sudo_lifecycle.should_quit());
    CHECK(!sudo_exit.job_cancel_sent());
    CHECK(finish_calls == 0);
}
