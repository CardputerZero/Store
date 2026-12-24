/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "catalog_controller.hpp"

#include <algorithm>
#include <cassert>
#include <iostream>

namespace appstore {

bool can_upgrade_app(const StoreApp &app)
{
    return app.installable && app.installed && !app.installed_version.empty() &&
           app.version > app.installed_version;
}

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

int main()
{
    using namespace appstore_ui;
    AppStoreSessionState session;
    ShareCodeState share_code;
    int refreshes = 0;
    CatalogController controller(session, share_code, [&]() { ++refreshes; });

    assert(controller.ensure_selected() == nullptr);
    assert(refreshes == 1);
    assert(!controller.open_detail());
    assert(session.status.value() == "Catalog is still loading");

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
    assert(session.catalog.current_category_name() == "All");
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    assert(!session.catalog.select_category_by_name("Recommended"));
    assert(session.catalog.visible().size() == 3);
    assert(controller.open_detail() && session.screen == Screen::Detail);

    controller.select_adjacent_app(-1);
    assert(session.catalog.selected_index() == 2);
    controller.select_adjacent_app(1);
    assert(session.catalog.selected_index() == 0);
    controller.select_adjacent_category(1);
    assert(session.catalog.current_category_name() == "Tools");
    assert(!session.catalog.select_category_by_name("Installed"));
    controller.select_adjacent_category(1);
    assert(session.catalog.current_category_name() == "All");
    controller.select_adjacent_category(-1);
    assert(session.catalog.current_category_name() == "Tools");

    session.catalog.select_category_by_name("All");
    session.catalog.rebuild_visible();
    assert(controller.select_visible_app_by_id("b-id"));
    controller.cycle_sort_rule();
    assert(session.catalog.sort_rule() == appstore::SortRule::New);
    assert(session.catalog.selected_app()->id == "b-id");

    controller.open_share_code(1000);
    share_code.input() = "aaaa";
    controller.submit_share_code();
    assert(session.screen == Screen::Detail);
    assert(session.catalog.selected_app()->id == "a-id");

    controller.open_search();
    session.search.input() = "Tools";
    controller.submit_search();
    assert(session.search.results_active());
    assert(session.search.results().size() == 2);
    session.search.move_selection(1);
    controller.open_selected_search_result();
    assert(session.screen == Screen::Detail);
    assert(session.catalog.selected_app()->category == "Tools");
    assert(!session.search.results_active());

    controller.open_share_code(2000);
    share_code.input().clear();
    controller.submit_share_code();
    assert(share_code.message() == "Type a share code first.");

    summary.apps[1].installed = true;
    controller.apply_summary(summary);
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));
    assert(session.catalog.select_category_by_name("Installed"));
    session.catalog.rebuild_visible();
    assert(session.catalog.current_category_name() == "Installed");
    assert(session.catalog.visible().size() == 1);
    assert(session.catalog.selected_app()->id == "a-id");
    summary.apps[1].installed = false;
    controller.apply_summary(summary);
    assert(session.catalog.current_category_name() == "All");
    assert(!session.catalog.select_category_by_name("Installed"));
    assert(session.catalog.visible().size() == 3);

    // Ignore even an explicitly supplied empty Installed category from a registry.
    summary.categories.insert(summary.categories.begin() + 2, "Installed");
    controller.apply_summary(summary);
    assert(!session.catalog.select_category_by_name("Installed"));
    session.catalog.select_category_by_name("Tools");
    summary.apps[1].installed = true;
    controller.apply_summary(summary);
    assert(session.catalog.current_category_name() == "Tools");
    assert(std::count(session.catalog.categories().begin(), session.catalog.categories().end(), "Installed") == 1);
    summary.apps[1].installed = false;
    controller.apply_summary(summary);
    assert(session.catalog.current_category_name() == "Tools");

    // Older summaries must not restore the retired synthetic category.
    summary.categories = {"Recommended", "All", "Installed", "Tools", "Recommended"};
    controller.apply_summary(summary);
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    assert(session.catalog.current_category_name() == "Tools");
    assert(!session.catalog.select_category_by_name("Recommended"));
    assert(session.catalog.apps()[0].recommended);

    session.catalog.categories().insert(session.catalog.categories().begin(), "Recommended");
    assert(session.catalog.select_category_by_name("Recommended"));
    summary.categories.clear();
    controller.apply_summary(summary);
    assert(session.catalog.current_category_name() == "All");
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Tools"}));
    assert(session.catalog.visible().size() == 3);

    summary.warning = "Package installation still running";
    summary.package_running = true;
    controller.apply_summary(summary);
    assert(session.package_running);
    assert(session.status.value() == "Package installation still running");
    summary.warning.clear();
    summary.package_running = false;
    controller.apply_summary(summary);
    assert(!session.package_running);
    assert(session.status.value().empty());
    summary.package_running = true;
    summary.saw_meta = true;
    controller.apply_summary(summary);
    assert(session.package_running);
    appstore::SummaryData failed;
    failed.warning = "Unable to load cache";
    controller.apply_summary(failed);
    assert(session.package_running);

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
    assert((session.catalog.categories() ==
            std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    assert(std::count(session.catalog.categories().begin(), session.catalog.categories().end(), "Updates") == 1);
    assert(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    assert(session.catalog.current_category_name() == "Updates");
    assert(session.catalog.visible().size() == 1);
    assert(session.catalog.selected_app()->id == "u-id");

    updates.apps[0].installed_version = updates.apps[0].version;
    session.catalog.selected_app()->installed_version =
        session.catalog.selected_app()->version;
    session.catalog.rebuild_visible();
    assert(session.catalog.visible().empty());
    const int refreshes_before_empty_updates = refreshes;
    assert(controller.ensure_selected() == nullptr);
    assert(refreshes == refreshes_before_empty_updates);
    assert(session.catalog.current_category_name() == "Updates");

    controller.apply_summary(updates);
    assert(session.catalog.current_category_name() == "All");
    assert(!session.catalog.select_category_by_name("Updates"));
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));

    updates.categories = {"All", "Tools"};
    updates.apps[0].installed_version = "1.0";
    controller.apply_summary(updates);
    assert((session.catalog.categories() ==
            std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    assert(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    assert(session.catalog.visible().size() == 1);
    updates.apps[0].installed_version = updates.apps[0].version;
    controller.apply_summary(updates);
    assert(session.catalog.current_category_name() == "All");
    assert((session.catalog.categories() == std::vector<std::string>{"All", "Installed", "Tools"}));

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
    assert((session.catalog.categories() ==
            std::vector<std::string>{"All", "Installed", "Updates", "Tools"}));
    assert(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    assert(session.catalog.visible().size() == 2);
    assert(controller.select_visible_app_by_id("a-id"));
    session.screen = Screen::Detail;

    controller.apply_summary(multi);
    assert(session.catalog.current_category_name() == "Updates");
    assert(session.catalog.selected_app() && session.catalog.selected_app()->id == "a-id");

    multi.apps[0].installed_version = multi.apps[0].version;
    controller.apply_summary(multi);
    assert(session.catalog.current_category_name() == "All");
    assert(session.catalog.selected_app() && session.catalog.selected_app()->id == "a-id");
    assert(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    assert(session.catalog.visible().size() == 1);
    assert(session.catalog.selected_app() && session.catalog.selected_app()->id == "b-id");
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
    assert(session.catalog.select_category_by_name("Installed"));
    session.catalog.rebuild_visible();
    assert(controller.select_visible_app_by_id("d-id"));
    uninstalled.apps[0].installed = false;
    controller.apply_summary(uninstalled);
    assert(session.catalog.current_category_name() == "Installed");
    assert(session.catalog.selected_app() && session.catalog.selected_app()->id == "e-id");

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
    assert(session.catalog.select_category_by_name("Updates"));
    session.catalog.rebuild_visible();
    assert(controller.select_visible_app_by_id("f-id"));
    removal.apps.erase(removal.apps.begin());
    controller.apply_summary(removal);
    assert(session.catalog.current_category_name() == "Updates");
    assert(session.catalog.selected_app() && session.catalog.selected_app()->id == "g-id");

    std::cout << "catalog controller tests passed\n";
}
