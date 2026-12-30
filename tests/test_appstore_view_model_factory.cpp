/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_view_model_factory.hpp"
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

bool can_install_app(const StoreApp &app) { return app.installable; }
bool can_upgrade_app(const StoreApp &app)
{
    return app.installable && app.installed && !app.installed_version.empty() &&
           app.version > app.installed_version;
}
std::string review_label(const StoreApp &app) { return app.review_status; }
std::string job_action_label(const std::string &action)
{
    return action == "install" ? "Installing" : action;
}

std::string upper_ascii(std::string value)
{
    for (char &ch : value)
        if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    return value;
}

std::string match_key(std::string value)
{
    for (char &ch : value)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return value;
}

} // namespace appstore

TEST_CASE("appstore view model factory")
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    PackageJobState package_job;
    ShareCodeState share_code;
    AppStoreViewModelFactory factory(session, package_job, share_code);

    session.catalog.apps().resize(7);
    for (int i = 0; i < 7; ++i) {
        session.catalog.apps()[i].name = "App " + std::to_string(i);
        session.catalog.visible().push_back(i);
    }
    session.catalog.selected_index() = 0;
    auto catalog = factory.catalog(100, 6000);
    CHECK(catalog.name == "App 0");
    CHECK(catalog.app_count == 7);
    CHECK(catalog.sort_rule == appstore::SortRule::Updated);
    CHECK(catalog.installs == "- Installs");

    auto &app = session.catalog.apps()[0];
    CHECK(factory.detail(&app, 100, 6000).state == "Not installed");
    CHECK(factory.detail(&app, 100, 6000).installs == "-");
    app.install_count = 0;
    CHECK(factory.catalog(100, 6000).installs == "0 Installs");
    CHECK(factory.detail(&app, 100, 6000).installs == "0");
    app.install_count = 1;
    CHECK(factory.catalog(100, 6000).installs == "1 Install");
    CHECK(factory.detail(&app, 100, 6000).installs == "1");
    app.install_count = 12345;
    session.catalog.sort_rule() = appstore::SortRule::Installs;
    app.version = "2.0";
    app.installed = true;
    app.installed_version = "1.0";
    app.installable = true;
    app.review_status = "Approved";
    app.description = "Description";
    app.size = "20560446";
    app.updated_at = "2026-07-23T14:32:18+08:00";
    app.name = "A very long application name that must stay intact";
    auto detail = factory.detail(&app, 100, 6000);
    CHECK(detail.state == "Installed");
    CHECK(detail.app.installed_version == "1.0");
    CHECK(detail.installs == "12345");
    CHECK(detail.installable);
    CHECK(detail.description == "Description");
    CHECK(detail.app.size == "19.6 MB");
    CHECK(detail.updated == "2026-07-23 14:32");
    CHECK(detail.title == "A very long application name that must stay intact  2.0");
    CHECK(detail.version == "2.0");
    CHECK(detail.author == "-");

    CHECK(detail.app.permissions == 0);
    app.permissions = appstore::kPermissionNetwork | appstore::kPermissionCamera;
    detail = factory.detail(&app, 100, 6000);
    CHECK(detail.app.permissions == (appstore::kPermissionNetwork | appstore::kPermissionCamera));
    catalog = factory.catalog(100, 6000);
    CHECK(catalog.version == "2.0");
    CHECK(catalog.size == "19.6 MB");
    CHECK(catalog.updated == "2026-07-23");
    CHECK(catalog.installs == "12345 Installs");
    CHECK(catalog.sort_rule == appstore::SortRule::Installs);
    CHECK(catalog.update_available);
    app.installed_version = app.version;
    CHECK(!factory.catalog(100, 6000).update_available);
    app.version = "1.0";
    app.installed_version = "2.0";
    CHECK(!factory.catalog(100, 6000).update_available);
    app.version = "2.0";
    app.installed_version = "1.0";
    app.installable = false;
    CHECK(!factory.catalog(100, 6000).update_available);
    app.installable = true;
    app.installed = false;
    CHECK(!factory.catalog(100, 6000).update_available);
    app.installed = true;
    session.catalog.categories().push_back("Installed");
    session.catalog.select_category_by_name("Installed");
    session.catalog.rebuild_visible();
    catalog = factory.catalog(100, 6000);
    CHECK(catalog.app_count == 1);
    CHECK(catalog.selected_index == 0);
    app.installed = false;
    session.catalog.rebuild_visible();
    catalog = factory.catalog(100, 6000);
    CHECK(catalog.show_empty);
    CHECK(catalog.app_count == 0);
    CHECK(catalog.sort_rule == appstore::SortRule::Installs);
    CHECK(catalog.installs.empty());
    CHECK(catalog.empty_message == "No installed apps");
    CHECK(!catalog.update_available);
    session.catalog.categories().push_back("Updates");
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    catalog = factory.catalog(100, 6000);
    CHECK(catalog.show_empty);
    CHECK(catalog.empty_message == "No updates available");
    CHECK(session.catalog.select_category_by_name("Installed"));
    session.catalog.rebuild_visible();
    app.installed = true;

    app.name = "Line one\nLine two";
    app.version = "2.0\tbeta";
    detail = factory.detail(&app, 100, 6000);
    CHECK(detail.title == "Line one Line two  2.0 beta");
    CHECK(detail.version == "2.0 beta");
    app.name = "App 0";
    app.version = "2.0";

    session.status.value() = "Refreshing";
    detail = factory.detail(&app, 101, 6000);
    CHECK(detail.show_status);
    CHECK(detail.description == "Description");

    package_job.running = true;
    package_job.action = "install";
    package_job.title = "Demo";
    package_job.detail = "Downloading";
    package_job.progress = 25;
    package_job.start_tick = 0xFFFFFF00U;
    auto progress = factory.progress(0x000007D0U);
    CHECK(progress.action == "Installing");
    CHECK(progress.detail == "Downloading 25%");
    CHECK(progress.elapsed_seconds == 2);
    CHECK(progress.footer_hint == "Please wait");
    package_job.phase = PackageJobPhase::Prepare;
    CHECK(factory.progress(0).footer_hint == "Esc cancels");
    package_job.phase = PackageJobPhase::Sudo;
    CHECK(factory.progress(0).footer_hint == "Esc cancels \xC2\xB7 Continues if closed");

    auto error = factory.error();
    CHECK(error.title == "OPERATION FAILED");
    CHECK(error.message == "Package operation failed.");
    auto initialization = factory.initialization();
    CHECK(initialization.title == "Connecting…");
    CHECK(initialization.percent == -1);
    CHECK(!initialization.failed);
    session.sync.status.phase = "registry";
    session.sync.status.percent = 40;
    session.sync.status.url = "https://example.test/apps/registry.json";
    initialization = factory.initialization();
    CHECK(initialization.title == "Updating Catalog…");
    CHECK(initialization.source == "example.test");
    CHECK(initialization.percent == 40);
    session.sync.status.cancel_requested = true;
    CHECK(factory.initialization().title == "Cancelling…");
    session.sync.status = {};
    // The alert gives the reason, then what to do about it.
    session.sync.startup_failed = true;
    session.error.message = "Wi-Fi unavailable";
    initialization = factory.initialization();
    CHECK(initialization.failed);
    CHECK(initialization.error_title == "Cannot Connect to Store");
    CHECK(initialization.error_message ==
           "Wi-Fi unavailable. Check Wi\u2011Fi or change server in Settings.");
    session.sync.startup_failed = false;
    session.error.clear();

    appstore::RegistryData registry_data;
    registry_data.region = {"auto", "Auto", "", "CN"};
    registry_data.entries.push_back(
        {appstore::SharedRegistryStore::kChinaRegistryUrl, "CardputerZero Hub", "ok", "1",
         "now", "Registry offline; using cached catalog", "CN", true, true});
    session.registry.apply(registry_data);
    auto settings = factory.settings(false);
    CHECK(settings.active_region == "CN");
    CHECK(settings.region_code == "auto");
    CHECK(settings.registry_url == appstore::SharedRegistryStore::kChinaRegistryUrl);
    CHECK(settings.status == "Registry offline; using cached catalog");
    CHECK(settings.status_is_error);
    CHECK(session.registry.schedule_region("CN", 100));
    settings = factory.settings(false);
    CHECK(settings.status == "Region update pending...");
    CHECK(!settings.status_is_error);
    CHECK(session.registry.take_due_region(2100, 2000, false));
    settings = factory.settings(true);
    CHECK(settings.status == "Registry operation running...");
    CHECK(!settings.status_is_error);

    share_code.input() = "ABC123";
    auto share = factory.share_code();
    CHECK(share.title == "Share Code");
    CHECK(share.input == "ABC123");
    CHECK(share.accent == 0x58A6FF);

    session.search.input() = "App";
    CHECK(!session.search.submit(session.catalog.apps()).has_value());
    CHECK(session.search.results_active());
    session.search.selected_index() = 6;
    auto search = factory.search();
    CHECK(search.result_count == 7);
    REQUIRE(search.rows.size() == 3);
    CHECK(search.rows.back().selected);
    CHECK(search.rows.back().name == "App 6");
}
