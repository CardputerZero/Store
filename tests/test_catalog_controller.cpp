/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "catalog_controller.hpp"

#include <algorithm>

namespace appstore {

std::string one_line(std::string value, size_t max_len)
{
    if (value.size() > max_len) value.resize(max_len);
    return value;
}

void sort_apps(std::vector<StoreApp> &apps, SortRule rule)
{
    if (rule == SortRule::Default) return;
    std::stable_sort(apps.begin(), apps.end(), [](const StoreApp &left, const StoreApp &right) {
        return left.name < right.name;
    });
}

} // namespace appstore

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
    CHECK(session.catalog.sort_rule() == appstore::SortRule::New);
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
}
