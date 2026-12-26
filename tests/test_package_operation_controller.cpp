/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "package_operation_controller.hpp"

#include <condition_variable>
#include <mutex>

namespace appstore {

std::string one_line(std::string value, size_t max_len)
{
    if (value.size() > max_len) value.resize(max_len);
    return value;
}

std::string upper_ascii(std::string value)
{
    for (char &ch : value) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    return value;
}

std::string job_action_label(const std::string &action) { return action; }
std::string backend_error_message(const std::string &output)
{
    return output.find("ERROR") == std::string::npos ? std::string() : "Backend failed";
}

} // namespace appstore

TEST_CASE("package operation controller")
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    appstore::StoreApp app;
    app.id = "demo";
    app.name = "Demo";
    app.version = "2.0";
    session.catalog.apps().push_back(app);
    std::vector<std::string> backend_args;
    PackageJobService service(
        [&backend_args](const std::vector<std::string> &args, int *rc) {
            backend_args = args;
            *rc = 0;
            return std::string("PACKAGE_JOB\tinstall\t/tmp/pkg\t0\t\ttx-1\t/tmp/pending\n");
        });
    ExitController exit;
    std::mutex mutex;
    std::condition_variable done;
    int finished_workers = 0;
    appstore::DetachedWorkerLauncher workers({}, [&]() {
        std::lock_guard<std::mutex> lock(mutex);
        ++finished_workers;
        done.notify_all();
    });
    int sudo_starts = 0;
    int summaries = 0;
    int renders = 0;
    PackageOperationController controller(
        session, service, workers, exit,
        {[&]() {
             ++sudo_starts;
             service.state().phase = PackageJobPhase::Sudo;
             service.state().sudo_request_id = 77;
             service.state().detail = "Waiting for sudo";
             return true;
         },
         [](uint64_t) { return 0; },
         [&]() { ++summaries; },
         [&]() { ++renders; },
         []() { return false; }});

    service.state().begin("install", "demo", "Demo", 100);
    controller.poll(179, 80);
    CHECK(service.state().pending_start);
    controller.poll(180, 80);
    {
        std::unique_lock<std::mutex> lock(mutex);
        done.wait(lock, [&]() { return finished_workers == 1; });
    }
    CHECK(backend_args == std::vector<std::string>({"--prepare-package", "install", "demo"}));
    controller.poll(200, 80);
    CHECK(sudo_starts == 1);
    CHECK(service.state().phase == PackageJobPhase::Sudo);
    CHECK(service.state().transaction_id == "tx-1");
    service.state().append_output(
        "PROGRESS\tverify\t0\t0\t-1\tVerifying package\n");
    controller.poll(205, 80);
    CHECK(service.state().stage == "verify");
    CHECK(service.state().detail == "Verifying package");

    service.state().phase = PackageJobPhase::Repair;
    service.state().repairing = true;
    service.state().pending_start = false;
    service.state().complete_backend("PACKAGE_REPAIR_READY\tdemo\tdemo-package\t1\n", 0, true);
    controller.poll(210, 80);
    CHECK(service.state().phase == PackageJobPhase::Prepare);
    CHECK(service.state().pending_start);
    CHECK(session.status.value() == "Starting system package repair...");
    service.state().pending_start = false;

    controller.finish(
        "PACKAGE_REPAIRED\tdemo\tdemo-package\trolled back\n"
        "PACKAGE_RESULT\trepair-rollback\tdemo\tdemo-package\t\n", 0);
    CHECK(!session.catalog.apps()[0].installed);
    CHECK(session.status.value() == "Package state repaired");
    CHECK((session.screen == Screen::Detail && summaries == 1));
    CHECK(!service.state().running);

    service.state().begin("upgrade", "demo", "Demo", 225);
    service.state().repairing = true;
    controller.finish(
        "PACKAGE_REPAIRED\tdemo\tdemo-package\trestored\n"
        "PACKAGE_RESULT\trepair-restored\tdemo\tdemo-package\t1.1\n", 0);
    CHECK(session.catalog.apps()[0].installed);
    CHECK(session.catalog.apps()[0].installed_version == "1.1");
    CHECK(session.status.value() == "Package state repaired");

    service.state().begin("install", "demo", "Demo", 250);
    controller.finish("PACKAGE_RESULT\tINSTALLED\tdemo\tDemo\t2.1\n", 0);
    CHECK(session.catalog.apps()[0].installed);
    CHECK(session.catalog.apps()[0].installed_version == "2.1");
    CHECK(session.status.value() == "Installed. Exit Store to test.");

    service.state().begin("uninstall", "demo", "Demo", 300);
    exit.job_cancel_sent() = true;
    controller.finish("PACKAGE_RESULT\tUNINSTALLED\tdemo\tDemo\t\n", 0);
    CHECK(!exit.job_cancel_sent());
    CHECK(!session.catalog.apps()[0].installed);
    CHECK(session.status.value() == "Deleted");
    CHECK(session.screen == Screen::Home);

    service.state().begin("upgrade", "demo", "Demo", 400);
    controller.finish("ERROR\tbroken\n", 1);
    CHECK(session.screen == Screen::ErrorDialog);
    CHECK(session.error.title == "UPGRADE FAILED");
    CHECK(session.error.detail == "Backend failed");
    CHECK(!session.error.repairable);

    service.state().begin("install", "demo", "Demo", 500);
    controller.finish(
        "ERROR\tpackage pending path is not the Store transaction file\n", 1);
    CHECK(session.error.repairable);
    CHECK(session.error.repair_action == "install");
    CHECK(session.error.repair_app_id == "demo");

    service.state().begin("install", "demo", "Demo", 550);
    controller.finish(
        "PENDING_CONFLICT\told-app\tupgrade\told-package\n"
        "ERROR\tanother package transaction is pending; finish or retry its original operation\n",
        1);
    CHECK(session.error.repairable);
    CHECK(session.error.repair_action == "upgrade");
    CHECK(session.error.repair_app_id == "old-app");
    CHECK(session.error.repair_title == "old-package");
    CHECK(session.error.detail.find("Enter Repair") != std::string::npos);

    service.state().begin("install", "demo", "Demo", 600);
    controller.finish(
        "dpkg: error: trying to overwrite '/shared/font', which is also in package applaunch\n"
        "ERROR\tpackage manager failed with exit code 1\n", 1);
    CHECK(session.screen == Screen::Confirm);
    CHECK(session.confirmation.action() == "install");
    CHECK(session.confirmation.force_overwrite());
    CHECK(session.confirmation.focus() == 1);
    CHECK(session.confirmation.lines()[0] == "FILE OWNERSHIP CONFLICT");
    CHECK(renders >= 2);

    service.state().begin("install", "demo", "Demo", 650);
    controller.finish(
        "PENDING_BUSY\tflint\tinstall\tflint\n"
        "ERROR\tpackage transaction is still busy; flint install is still running\n",
        1);
    CHECK(session.screen == Screen::ErrorDialog);
    CHECK(session.error.title == "INSTALL IN PROGRESS");
    CHECK(session.error.message.find("flint") != std::string::npos);
    CHECK(session.error.detail.find("Wait") != std::string::npos);
    CHECK(!session.error.repairable);
    CHECK(session.status.value().empty());

    service.state().begin("install", "demo", "Demo", 700);
    controller.finish(
        "ERROR\tpackage manager timed out after 3600 seconds; it was stopped before completion\t1\n",
        1);
    CHECK(session.screen == Screen::ErrorDialog);
    CHECK(session.error.title == "INSTALL TIMED OUT");
    CHECK(!session.error.repairable);

    {
        AppStoreSessionState exiting_session;
        std::vector<std::string> exiting_args;
        PackageJobService exiting_service(
            [&exiting_args](const std::vector<std::string> &args, int *rc) {
                exiting_args = args;
                *rc = 0;
                return std::string("PACKAGE_JOB\tinstall\t/tmp/pkg\t0\t\ttx-exit\t/tmp/pending\n");
            });
        ExitController exiting_exit;
        std::mutex exiting_mutex;
        std::condition_variable exiting_done;
        int exiting_workers = 0;
        appstore::DetachedWorkerLauncher exiting_workers_launcher({}, [&]() {
            std::lock_guard<std::mutex> lock(exiting_mutex);
            ++exiting_workers;
            exiting_done.notify_all();
        });
        int exiting_starts = 0;
        int exiting_cancels = 0;
        PackageOperationController exiting_controller(
            exiting_session, exiting_service, exiting_workers_launcher, exiting_exit,
            {[&]() {
                 ++exiting_starts;
                 exiting_service.state().phase = PackageJobPhase::Sudo;
                 exiting_service.state().sudo_request_id = 11;
                 return true;
             },
             [&](uint64_t) { ++exiting_cancels; return 0; },
             {}, {}, []() { return true; }});
        exiting_service.state().begin("install", "demo", "Demo", 100);
        exiting_service.state().cancel_requested = true;
        exiting_controller.poll(180, 80);
        {
            std::unique_lock<std::mutex> lock(exiting_mutex);
            exiting_done.wait(lock, [&]() { return exiting_workers == 1; });
        }
        CHECK(exiting_args == std::vector<std::string>({"--prepare-package", "install", "demo"}));
        exiting_controller.poll(200, 80);
        CHECK((exiting_starts == 1 && exiting_cancels == 0));
        CHECK(exiting_service.state().phase == PackageJobPhase::Sudo);
        CHECK(!exiting_service.state().cancel_requested);
        CHECK(!exiting_service.state().cancel_by_user);
    }
}
