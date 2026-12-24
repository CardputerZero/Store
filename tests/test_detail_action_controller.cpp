/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "detail_action_controller.hpp"

namespace appstore {

std::string one_line(std::string value, size_t max_len)
{
    if (value.size() > max_len) value.resize(max_len);
    return value;
}

std::vector<std::string> wrap_display_text(std::string text, int)
{
    return {std::move(text)};
}

bool has_blocking_missing(const std::string &missing) { return !missing.empty(); }
std::string missing_install_message(const std::string &) { return "Missing dependencies"; }
bool can_install_app(const StoreApp &app) { return app.installable; }
bool can_reinstall_app(const StoreApp &app) { return app.installable && app.installed; }
bool can_upgrade_app(const StoreApp &app)
{
    return app.installable && app.installed && !app.installed_version.empty() &&
           app.version > app.installed_version;
}
std::string backend_error_message(const std::string &output) { return output; }

} // namespace appstore

std::vector<std::string> detail_screenshot_paths(const std::string &,
                                                  const appstore::StoreApp &)
{
    return {};
}

TEST_CASE("detail action controller")
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    PackageJobState package_job;
    std::string started_action;
    std::string started_app;
    bool plan_running = false;
    DetailActionController controller(
        session, package_job,
        [&](const std::string &action, const std::string &app_id) {
            started_action = action;
            started_app = app_id;
        },
        [&]() { return plan_running; });
    std::string screenshot_app;
    controller.set_screenshot_starter([&](const std::string &app_id) {
        screenshot_app = app_id;
        return true;
    });

    controller.install(nullptr);
    CHECK(session.status.value() == "No selected app");

    appstore::StoreApp app;
    app.id = "demo";
    app.name = "Demo";
    app.version = "2.0";
    app.installed_version = "1.0";
    session.catalog.categories() = {"All"};
    session.catalog.apps() = {app};
    session.catalog.rebuild_visible();

    controller.install(session.catalog.selected_app());
    CHECK(session.status.value() == "Only approved apps can install");

    session.catalog.selected_app()->installable = true;
    controller.install(session.catalog.selected_app());
    CHECK((started_action == "install" && started_app == "demo"));
    CHECK(session.confirmation.action() == "install");

    session.screen = Screen::Detail;
    const std::string plan = "PLAN\tdemo\tDemo\t2.0\t12 MB\t80 MB\tlibfoo\t\n";
    CHECK(controller.apply_plan_result("install", "demo", Screen::Detail, 0, plan));
    CHECK(session.screen == Screen::Confirm);
    CHECK(!session.confirmation.lines().empty());

    CHECK(controller.execute_confirmation(1234));
    CHECK((package_job.running && package_job.pending_start));
    CHECK((package_job.action == "install" && package_job.app_id == "demo"));
    CHECK(session.screen == Screen::Progress);

    package_job.reset();
    session.catalog.selected_app()->installed = true;
    session.screen = Screen::Detail;
    session.free_space = "42 MB";
    controller.remove(session.catalog.selected_app());
    CHECK(session.screen == Screen::Confirm);
    CHECK(session.confirmation.lines()[0] == "Delete Demo");
    controller.cancel_confirmation();
    CHECK((session.screen == Screen::Detail && session.confirmation.action().empty()));

    const std::string action_before_latest = started_action;
    session.catalog.selected_app()->installed_version = session.catalog.selected_app()->version;
    session.status.value().clear();
    controller.upgrade(session.catalog.selected_app());
    assert(session.status.value() == "Already latest");
    assert(session.screen == Screen::Detail);
    assert(started_action == action_before_latest && session.confirmation.action().empty());
    session.catalog.selected_app()->version = "1.0";
    session.catalog.selected_app()->installed_version = "2.0";
    session.status.value().clear();
    controller.upgrade(session.catalog.selected_app());
    assert(session.status.value() == "Already latest");
    assert(session.screen == Screen::Detail);
    assert(started_action == action_before_latest && session.confirmation.action().empty());
    session.catalog.selected_app()->version = "2.0";
    session.catalog.selected_app()->installed_version = "1.0";
    session.status.value().clear();

    for (const auto origin : {Screen::Home, Screen::Detail}) {
        session.screen = origin;
        controller.upgrade(session.catalog.selected_app());
        CHECK((started_action == "upgrade" && started_app == "demo"));
        CHECK(session.screen == origin);
        CHECK(controller.apply_plan_result("upgrade", "demo", origin, 0, plan));
        controller.cancel_confirmation();
        CHECK((session.screen == origin && session.confirmation.action().empty()));
        controller.upgrade(session.catalog.selected_app());
        CHECK(controller.apply_plan_result("upgrade", "demo", origin, 0, plan));
        CHECK(controller.execute_confirmation(1500));
        CHECK((package_job.action == "upgrade" && package_job.app_id == "demo"));
        CHECK((package_job.running && package_job.pending_start));
        CHECK(session.screen == Screen::Progress);
        package_job.reset();
    }

    session.screen = Screen::Home;
    controller.upgrade(session.catalog.selected_app());
    CHECK(!controller.apply_plan_result("upgrade", "demo", Screen::Home, 1, "Plan failed"));
    CHECK((session.screen == Screen::Home && session.status.value() == "Plan failed"));
    session.catalog.selected_app()->id = "other";
    CHECK(!controller.apply_plan_result("upgrade", "demo", Screen::Home, 0, plan));
    CHECK((session.screen == Screen::Home && session.confirmation.action().empty()));
    session.catalog.selected_app()->id = "demo";
    session.screen = Screen::Detail;
    CHECK(!controller.apply_plan_result("upgrade", "demo", Screen::Home, 0, plan));
    CHECK((session.screen == Screen::Detail && session.confirmation.action().empty()));

    session.screen = Screen::Home;
    CHECK(!controller.apply_plan_result("upgrade", "demo", Screen::Detail, 0, plan));
    CHECK(session.status.value() == "Install plan expired");

    plan_running = true;
    session.screen = Screen::Detail;
    controller.start_confirmation("upgrade");
    CHECK(session.status.value() == "Plan check already running");

    CHECK(controller.open_screenshots(900));
    CHECK(session.screen == Screen::Screenshots);
    CHECK(screenshot_app == "demo");
    CHECK(session.detail_media.loading());

    session.detail_media.finish_loading("demo", false);
    screenshot_app.clear();
    controller.ensure_screenshots();
    CHECK(screenshot_app.empty()); // Empty results must not trigger a fetch loop.
    session.catalog.selected_app()->id = "no-shots";
    session.catalog.selected_app()->screenshot_count = 0;
    controller.ensure_screenshots();
    CHECK(screenshot_app.empty());
    session.catalog.selected_app()->id = "with-shots";
    session.catalog.selected_app()->screenshot_count = 2;
    controller.ensure_screenshots();
    CHECK((screenshot_app == "with-shots" && session.detail_media.loading()));
}
