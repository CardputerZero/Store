/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "../main/ui/package_job_state.hpp"
#include "../main/interface/package_cancel_marker.hpp"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

int main()
{
    appstore_ui::PackageJobState state;
    state.begin("install", "app.id", "App", 42);
    assert(state.running && state.pending_start);
    assert(state.phase == appstore_ui::PackageJobPhase::Prepare);
    assert(state.action == "install" && state.app_id == "app.id");

    state.complete_backend("PACKAGE_RESULT\tOK\n", 0, true);
    auto result = state.result_snapshot();
    assert(result.done && result.rc == 0);
    assert(result.output.find("PACKAGE_RESULT") != std::string::npos);

    assert(state.parse_prepare_output(
        "PACKAGE_JOB\tinstall\tpkg.deb\t1\tapp.desktop\ttx-1\t/tmp/pending\t/bin/app\n"));
    const auto arguments = state.sudo_arguments("appstore");
    assert(arguments.size() == 14);
    assert(arguments[0] == "appstore" && arguments[1] == "--package-helper");
    assert(arguments[2] == "install" && arguments[4] == "pkg.deb");
    assert(arguments.back() == "/bin/app");
    const auto detached = state.sudo_arguments("appstore", true);
    assert(detached.size() == arguments.size() + 6);
    assert(detached[0] == "/usr/bin/systemd-run");
    assert(detached[1] == "--scope" && detached[2] == "--quiet" &&
           detached[3] == "--collect" && detached[4] == "--expand-environment=no" &&
           detached[5] == "--");
    assert(detached[6] == "appstore" && detached[7] == "--package-helper");
    assert(detached[8] == "install" && detached[10] == "pkg.deb");
    assert(detached.back() == "/bin/app");

    const std::string marker_dir =
        (std::filesystem::temp_directory_path() / ("appstore-cancel-test-" + std::to_string(::getpid()))).string();
    std::filesystem::create_directories(marker_dir);
    const std::string pending = marker_dir + "/pending-package.json";
    assert(appstore::package_cancel_marker_path(pending) == marker_dir + "/package-cancel");
    assert(!appstore::package_cancel_requested(pending, "tx-1"));
    assert(appstore::write_package_cancel_marker(pending, "tx-1"));
    assert(appstore::package_cancel_requested(pending, "tx-1"));
    assert(!appstore::package_cancel_requested(pending, "tx-2"));
    appstore::clear_package_cancel_marker(pending);
    assert(!appstore::package_cancel_requested(pending, "tx-1"));
    const std::string marker = appstore::package_cancel_marker_path(pending);
    assert(::mkfifo(marker.c_str(), 0600) == 0);
    assert(!appstore::package_cancel_requested(pending, "tx-1"));
    assert(!appstore::write_package_cancel_marker(pending, "tx-1"));
    ::unlink(marker.c_str());
    const std::string target = marker_dir + "/target";
    assert(appstore::write_package_cancel_marker(pending, "tx-1"));
    std::filesystem::rename(marker, target);
    assert(::symlink(target.c_str(), marker.c_str()) == 0);
    assert(!appstore::package_cancel_requested(pending, "tx-1"));
    assert(!appstore::write_package_cancel_marker(pending, "tx-1"));
    ::unlink(marker.c_str());
    assert(appstore::sudo_result_needs_cancel_marker(true, false, false));
    assert(!appstore::sudo_result_needs_cancel_marker(false, true, false));
    assert(!appstore::sudo_result_needs_cancel_marker(false, false, true));
    assert(!appstore::sudo_result_needs_cancel_marker(false, false, false));
    std::filesystem::remove_all(marker_dir);

    state.clear_backend_result(false);
    result = state.result_snapshot();
    assert(!result.done && result.rc == -1);
    assert(result.output.find("PACKAGE_RESULT") != std::string::npos);

    state.begin("install", "app.id", "App", 42, true);
    assert(state.parse_prepare_output(
        "PACKAGE_JOB\tinstall\tpkg.deb\t0\tapp.desktop\ttx-2\t/tmp/pending\n"));
    const auto forced_arguments = state.sudo_arguments("appstore");
    assert(state.force_overwrite);
    assert(std::find(forced_arguments.begin(), forced_arguments.end(),
                     "--package-force-overwrite") != forced_arguments.end());

    state.repairing = true;
    assert(state.parse_prepare_output(
        "PACKAGE_JOB\trepair\tdemo-package\t0\t\ttx-repair\t/tmp/pending\n"));
    const auto repair_arguments = state.sudo_arguments("appstore");
    assert(repair_arguments[2] == "repair" && repair_arguments[4] == "demo-package");

    state.reset();
    assert(!state.running && !state.pending_start);
    assert(!state.repairing);
    assert(state.phase == appstore_ui::PackageJobPhase::Idle);
    assert(state.result_snapshot().output.empty());
    return 0;
}
