/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_backend_bridge.hpp"
#include "catalog_controller.hpp"

#include <algorithm>

// Substitute just the transport. Exercise the real TSV parser and sort functions.
#define def_hal_fun(signature, name) eventpp::CallbackList<signature> name;
#include "appstore_bridge_plan.h"
#undef def_hal_fun

void init_appstore_backend_bridge() {}

TEST_CASE("summary accepts older rows and distinguishes missing, zero and large install counts")
{
    using namespace appstore;
    const std::string row = "APP\tid\tApp\t1\tTools\t0\t0\t110\tDemo\tAuthor\t\t\t\t\tHub\t"
                            "\tapproved\t1\t\tTools\tapp\t2\t5";
    std::string reply;
    const auto handle = appstore_signal_backend_api.append(
        [&](std::list<std::string> args, std::function<void(int, std::string)> callback) {
            CHECK(args == std::list<std::string>{"--summary"});
            callback(0, reply);
        });
    for (const auto &suffix : {"", "\t\t", "\t\t-5", "\t\t12x", "\t\t1.5", "\t\t9223372036854775808"}) {
        reply = row + suffix + "\n";
        const auto summary = load_summary(SortRule::Installs);
        REQUIRE(summary.apps.size() == 1);
        const auto &app = summary.apps.front();
        CHECK(app.install_count == -1);
        CHECK(app.published_at.empty());
        CHECK(app.permissions == 5);
        CHECK(app.screenshot_count == 2);
    }
    for (const int64_t count : {0LL, 4294967300LL}) {
        reply = row + "\t2026-12-16T03:04:05+00:00\t" + std::to_string(count) + "\n";
        const auto summary = load_summary(SortRule::Updated);
        REQUIRE(summary.apps.size() == 1);
        const auto &app = summary.apps.front();
        CHECK(app.install_count == count);
        CHECK(app.published_at == "2026-12-16T03:04:05+00:00");
        CHECK(app.updated_at == app.published_at);
    }
    appstore_signal_backend_api.remove(handle);
}

TEST_CASE("catalog cycles through four real sort orders and preserves the selection in a category")
{
    using namespace appstore_ui;
    using appstore::SortRule;
    AppStoreSessionState session;
    ShareCodeState share;
    CatalogController controller(session, share, {});
    appstore::SummaryData summary;
    summary.saw_meta = true;
    summary.categories = {"All", "Tools"};
    const auto add = [&](const char *id, const char *name, const char *updated,
                         const char *published, int64_t installs) {
        auto &app = summary.apps.emplace_back();
        app.id = id;
        app.name = name;
        app.category = "Tools";
        app.updated_at = updated;
        app.published_at = published;
        app.install_count = installs;
    };
    add("a", "alpha", "2026-11-10", "2026-11-08", 9);
    add("b", "Beta",  "2026-11-12", "2026-11-07", 0);
    add("c", "Gamma", "2026-11-11", "2026-11-09", 100);
    add("d", "Delta", "", "", -1);
    summary.apps.back().recommended = true;
    add("e", "Other", "2026-11-01", "2026-11-01", 101);
    summary.apps.back().category = "Games";
    controller.apply_summary(summary);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "b");
    controller.select_adjacent_category(1);
    REQUIRE(controller.select_visible_app_by_id("a"));
    const auto check_order = [&](SortRule rule, const char *label, const char *order) {
        CHECK(session.catalog.sort_rule() == rule);
        CHECK(appstore::sort_rule_label(rule) == label);
        CHECK(session.catalog.current_category_name() == "Tools");
        REQUIRE(session.catalog.selected_app() != nullptr);
        CHECK(session.catalog.selected_app()->id == "a");
        std::string ids;
        for (int index : session.catalog.visible()) ids += session.catalog.apps()[index].id;
        CHECK(ids == order);
    };
    check_order(SortRule::Updated, "Updated", "bcad");
    controller.cycle_sort_rule();
    check_order(SortRule::Published, "Published", "cabd");
    controller.cycle_sort_rule();
    check_order(SortRule::Name, "Name", "abdc");
    controller.cycle_sort_rule();
    check_order(SortRule::Installs, "Installs", "cabd");
    summary.apps[1].install_count = 100;
    controller.apply_summary(summary);
    check_order(SortRule::Installs, "Installs", "bcad");
    controller.cycle_sort_rule();
    check_order(SortRule::Updated, "Updated", "bcad");
}

TEST_CASE("catalog controller")
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    ShareCodeState share_code;
    int refreshes = 0;
    CatalogController controller(session, share_code, [&]() { ++refreshes; });

    REQUIRE(controller.ensure_selected() == nullptr);
    CHECK(refreshes == 1);
    CHECK(!controller.open_detail());
    CHECK(session.status.value() == "Catalog is still loading");

    auto make_app = [](const char *id, const char *code, const char *name,
                       const char *category) {
        appstore::StoreApp app;
        app.id = id;
        app.share_code = code;
        app.name = name;
        app.version = "1";
        app.category = category;
        app.recommended = true;
        app.review_status = "approved";
        return app;
    };
    appstore::SummaryData summary;
    summary.saw_meta = true;
    summary.categories = {"All", "Tools"};
    summary.apps = {make_app("b-id", "BBBB", "Beta", "Tools"),
                    make_app("a-id", "AAAA", "Alpha", "Tools"),
                    make_app("c-id", "CCCC", "Gamma", "Games")};
    summary.repo_status = "3 apps";
    controller.apply_summary(summary);
    CHECK(session.catalog.current_category_name() == "All");
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    CHECK(!session.catalog.select_category_by_name("Recommended"));
    CHECK(session.catalog.visible().size() == 3);
    CHECK((controller.open_detail() && session.screen == Screen::Detail));

    controller.select_adjacent_app(-1);
    CHECK(session.catalog.selected_index() == 2);
    controller.select_adjacent_app(1);
    CHECK(session.catalog.selected_index() == 0);
    controller.select_adjacent_category(1);
    CHECK(session.catalog.current_category_name() == "Tools");
    CHECK(!session.catalog.select_category_by_name("Installed"));
    controller.select_adjacent_category(1);
    CHECK(session.catalog.current_category_name() == "All");
    controller.select_adjacent_category(-1);
    CHECK(session.catalog.current_category_name() == "Tools");

    session.catalog.select_category_by_name("All");
    session.catalog.rebuild_visible();
    REQUIRE(controller.select_visible_app_by_id("b-id"));
    controller.cycle_sort_rule();
    CHECK(session.catalog.sort_rule() == appstore::SortRule::Published);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "b-id");

    controller.open_share_code(1000);
    share_code.input() = "aaaa";
    controller.submit_share_code();
    CHECK(session.screen == Screen::Detail);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "a-id");

    controller.open_search();
    session.search.input() = "Tools";
    controller.submit_search();
    CHECK(session.search.results_active());
    CHECK(session.search.results().size() == 2);
    session.search.move_selection(1);
    controller.open_selected_search_result();
    CHECK(session.screen == Screen::Detail);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->category == "Tools");
    CHECK(!session.search.results_active());

    controller.open_share_code(2000);
    share_code.input().clear();
    controller.submit_share_code();
    CHECK(share_code.message() == "Type a share code first.");

    summary.apps[1].installed = true;
    controller.apply_summary(summary);
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));
    CHECK(session.catalog.select_category_by_name("Installed"));
    session.catalog.rebuild_visible();
    CHECK(session.catalog.current_category_name() == "Installed");
    CHECK(session.catalog.visible().size() == 1);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "a-id");
    summary.apps[1].installed = false;
    controller.apply_summary(summary);
    CHECK(session.catalog.current_category_name() == "All");
    CHECK(!session.catalog.select_category_by_name("Installed"));
    CHECK(session.catalog.visible().size() == 3);

    // Ignore even an explicitly supplied empty Installed category from a registry.
    summary.categories.insert(summary.categories.begin() + 2, "Installed");
    controller.apply_summary(summary);
    CHECK(!session.catalog.select_category_by_name("Installed"));
    session.catalog.select_category_by_name("Tools");
    summary.apps[1].installed = true;
    controller.apply_summary(summary);
    CHECK(session.catalog.current_category_name() == "Tools");
    CHECK(std::count(session.catalog.categories().begin(), session.catalog.categories().end(), "Installed") == 1);
    summary.apps[1].installed = false;
    controller.apply_summary(summary);
    CHECK(session.catalog.current_category_name() == "Tools");

    // Older summaries must not restore the retired synthetic category.
    summary.categories = {"Recommended", "All", "Installed", "Tools", "Recommended"};
    controller.apply_summary(summary);
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    CHECK(session.catalog.current_category_name() == "Tools");
    CHECK(!session.catalog.select_category_by_name("Recommended"));
    CHECK(session.catalog.apps()[0].recommended);

    session.catalog.categories().insert(session.catalog.categories().begin(), "Recommended");
    CHECK(session.catalog.select_category_by_name("Recommended"));
    summary.categories.clear();
    controller.apply_summary(summary);
    CHECK(session.catalog.current_category_name() == "All");
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    CHECK(session.catalog.visible().size() == 3);

    summary.warning = "Package installation still running";
    summary.package_running = true;
    controller.apply_summary(summary);
    CHECK(session.package_running);
    CHECK(session.status.value() == "Package installation still running");
    summary.warning.clear();
    summary.package_running = false;
    controller.apply_summary(summary);
    CHECK(!session.package_running);
    CHECK(session.status.value().empty());
    summary.package_running = true;
    summary.saw_meta = true;
    controller.apply_summary(summary);
    CHECK(session.package_running);
    appstore::SummaryData failed;
    failed.warning = "Unable to load cache";
    controller.apply_summary(failed);
    CHECK(session.package_running);

    appstore::SummaryData updates;
    updates.saw_meta = true;
    updates.categories = {"All", "Tools", "Updates"};
    updates.apps = {make_app("u-id", "UUUU", "Updateable", "Tools"),
                    make_app("n-id", "NNNN", "Latest", "Tools")};
    updates.apps[0].installed = true;
    updates.apps[0].installable = true;
    updates.apps[0].version = "2.0";
    updates.apps[0].installed_version = "1.0";
    updates.apps[1].installed = true;
    updates.apps[1].installable = true;
    updates.apps[1].version = "1.0";
    updates.apps[1].installed_version = "1.0";
    controller.apply_summary(updates);
    CHECK((session.catalog.categories() ==
           std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    CHECK(std::count(session.catalog.categories().begin(), session.catalog.categories().end(), "Updates") == 1);
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    CHECK(session.catalog.current_category_name() == "Updates");
    CHECK(session.catalog.visible().size() == 1);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "u-id");

    updates.apps[0].installed_version = updates.apps[0].version;
    session.catalog.selected_app()->installed_version =
        session.catalog.selected_app()->version;
    session.catalog.rebuild_visible();
    CHECK(session.catalog.visible().empty());
    const int refreshes_before_empty_updates = refreshes;
    CHECK(controller.ensure_selected() == nullptr);
    CHECK(refreshes == refreshes_before_empty_updates);
    CHECK(session.catalog.current_category_name() == "Updates");

    controller.apply_summary(updates);
    CHECK(session.catalog.current_category_name() == "All");
    CHECK(!session.catalog.select_category_by_name("Updates"));
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));

    updates.categories = {"All", "Tools"};
    updates.apps[0].installed_version = "1.0";
    controller.apply_summary(updates);
    CHECK((session.catalog.categories() ==
           std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    CHECK(session.catalog.visible().size() == 1);
    updates.apps[0].installed_version = updates.apps[0].version;
    controller.apply_summary(updates);
    CHECK(session.catalog.current_category_name() == "All");
    CHECK((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));

    appstore::SummaryData multi;
    multi.saw_meta = true;
    multi.categories = {"All", "Tools"};
    multi.apps = {make_app("a-id", "AAAA", "Alpha", "Tools"),
                  make_app("b-id", "BBBB", "Beta", "Tools"),
                  make_app("c-id", "CCCC", "Gamma", "Tools")};
    for (auto &app : multi.apps) {
        app.installed = true;
        app.installable = true;
    }
    multi.apps[0].version = "2.0";
    multi.apps[0].installed_version = "1.0";
    multi.apps[1].version = "2.0";
    multi.apps[1].installed_version = "1.0";
    multi.apps[2].version = "1.0";
    multi.apps[2].installed_version = "2.0";
    controller.apply_summary(multi);
    CHECK((session.catalog.categories() ==
           std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    CHECK(session.catalog.visible().size() == 2);
    CHECK(controller.select_visible_app_by_id("a-id"));
    session.screen = Screen::Detail;

    controller.apply_summary(multi);
    CHECK(session.catalog.current_category_name() == "Updates");
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "a-id");

    multi.apps[0].installed_version = multi.apps[0].version;
    controller.apply_summary(multi);
    CHECK(session.catalog.current_category_name() == "All");
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "a-id");
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    CHECK(session.catalog.visible().size() == 1);
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "b-id");
    session.screen = Screen::Home;

    appstore::SummaryData uninstalled;
    uninstalled.saw_meta = true;
    uninstalled.categories = {"All", "Tools"};
    uninstalled.apps = {make_app("d-id", "DDDD", "Delta", "Tools"),
                        make_app("e-id", "EEEE", "Echo", "Tools")};
    for (auto &app : uninstalled.apps) {
        app.installed = true;
        app.installable = true;
        app.version = "1.0";
        app.installed_version = "1.0";
    }
    controller.apply_summary(uninstalled);
    CHECK(session.catalog.select_category_by_name("Installed"));
    session.catalog.rebuild_visible();
    CHECK(controller.select_visible_app_by_id("d-id"));
    uninstalled.apps[0].installed = false;
    controller.apply_summary(uninstalled);
    CHECK(session.catalog.current_category_name() == "Installed");
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "e-id");

    appstore::SummaryData removal;
    removal.saw_meta = true;
    removal.categories = {"All", "Tools"};
    removal.apps = {make_app("f-id", "FFFF", "Foxtrot", "Tools"),
                    make_app("g-id", "GGGG", "Golf", "Tools")};
    for (auto &app : removal.apps) {
        app.installed = true;
        app.installable = true;
        app.version = "2.0";
        app.installed_version = "1.0";
    }
    controller.apply_summary(removal);
    CHECK(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    CHECK(controller.select_visible_app_by_id("f-id"));
    removal.apps.erase(removal.apps.begin());
    controller.apply_summary(removal);
    CHECK(session.catalog.current_category_name() == "Updates");
    REQUIRE(session.catalog.selected_app() != nullptr);
    CHECK(session.catalog.selected_app()->id == "g-id");
}
