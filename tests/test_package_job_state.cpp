/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/ui/package_job_state.hpp"
#include "../main/interface/package_cancel_marker.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

TEST_CASE("package job state tracks phases, sudo arguments and cancel marker")
{
    appstore_ui::PackageJobState state;
    state.begin("install", "app.id", "App", 42);
    CHECK((state.running && state.pending_start));
    CHECK(state.phase == appstore_ui::PackageJobPhase::Prepare);
    CHECK((state.action == "install" && state.app_id == "app.id"));

    state.complete_backend("PACKAGE_RESULT\tOK\n", 0, true);
    auto result = state.result_snapshot();
    CHECK((result.done && result.rc == 0));
    CHECK(result.output.find("PACKAGE_RESULT") != std::string::npos);

    CHECK(state.parse_prepare_output(
        "PACKAGE_JOB\tinstall\tpkg.deb\t1\tapp.desktop\ttx-1\t/tmp/pending\t/bin/app\n"));
    const auto arguments = state.sudo_arguments("appstore");
    REQUIRE(arguments.size() == 14);
    CHECK((arguments[0] == "appstore" && arguments[1] == "--package-helper"));
    CHECK((arguments[2] == "install" && arguments[4] == "pkg.deb"));
    CHECK(arguments.back() == "/bin/app");
    const auto detached = state.sudo_arguments("appstore", true);
    REQUIRE(detached.size() == arguments.size() + 6);
    CHECK(detached[0] == "/usr/bin/systemd-run");
    CHECK((detached[1] == "--scope" && detached[2] == "--quiet" &&
           detached[3] == "--collect" && detached[4] == "--expand-environment=no" &&
           detached[5] == "--"));
    CHECK((detached[6] == "appstore" && detached[7] == "--package-helper"));
    CHECK((detached[8] == "install" && detached[10] == "pkg.deb"));
    CHECK(detached.back() == "/bin/app");

    const std::string marker_dir =
        (std::filesystem::temp_directory_path() / ("appstore-cancel-test-" + std::to_string(::getpid()))).string();
    std::filesystem::create_directories(marker_dir);
    const std::string pending = marker_dir + "/pending-package.json";
    CHECK(appstore::package_cancel_marker_path(pending) == marker_dir + "/package-cancel");
    CHECK(!appstore::package_cancel_requested(pending, "tx-1"));
    CHECK(appstore::write_package_cancel_marker(pending, "tx-1"));
    CHECK(appstore::package_cancel_requested(pending, "tx-1"));
    CHECK(!appstore::package_cancel_requested(pending, "tx-2"));
    appstore::clear_package_cancel_marker(pending);
    CHECK(!appstore::package_cancel_requested(pending, "tx-1"));
    const std::string marker = appstore::package_cancel_marker_path(pending);
    CHECK(::mkfifo(marker.c_str(), 0600) == 0);
    CHECK(!appstore::package_cancel_requested(pending, "tx-1"));
    CHECK(!appstore::write_package_cancel_marker(pending, "tx-1"));
    ::unlink(marker.c_str());
    const std::string target = marker_dir + "/target";
    CHECK(appstore::write_package_cancel_marker(pending, "tx-1"));
    std::filesystem::rename(marker, target);
    CHECK(::symlink(target.c_str(), marker.c_str()) == 0);
    CHECK(!appstore::package_cancel_requested(pending, "tx-1"));
    CHECK(!appstore::write_package_cancel_marker(pending, "tx-1"));
    ::unlink(marker.c_str());
    CHECK(appstore::sudo_result_needs_cancel_marker(true, false, false));
    CHECK(!appstore::sudo_result_needs_cancel_marker(false, true, false));
    CHECK(!appstore::sudo_result_needs_cancel_marker(false, false, true));
    CHECK(!appstore::sudo_result_needs_cancel_marker(false, false, false));
    std::filesystem::remove_all(marker_dir);

    state.clear_backend_result(false);
    result = state.result_snapshot();
    CHECK((!result.done && result.rc == -1));
    CHECK(result.output.find("PACKAGE_RESULT") != std::string::npos);

    state.begin("install", "app.id", "App", 42, true);
    CHECK(state.parse_prepare_output(
        "PACKAGE_JOB\tinstall\tpkg.deb\t0\tapp.desktop\ttx-2\t/tmp/pending\n"));
    const auto forced_arguments = state.sudo_arguments("appstore");
    CHECK(state.force_overwrite);
    CHECK(std::find(forced_arguments.begin(), forced_arguments.end(),
                    "--package-force-overwrite") != forced_arguments.end());

    state.repairing = true;
    CHECK(state.parse_prepare_output(
        "PACKAGE_JOB\trepair\tdemo-package\t0\t\ttx-repair\t/tmp/pending\n"));
    const auto repair_arguments = state.sudo_arguments("appstore");
    REQUIRE(repair_arguments.size() > 4);
    CHECK((repair_arguments[2] == "repair" && repair_arguments[4] == "demo-package"));

    state.reset();
    CHECK((!state.running && !state.pending_start));
    CHECK(!state.repairing);
    CHECK(state.phase == appstore_ui::PackageJobPhase::Idle);
    CHECK(state.result_snapshot().output.empty());
}
