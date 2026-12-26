/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/ui/catalog_state.hpp"

TEST_CASE("CatalogState category selection and visibility")
{
    appstore_ui::CatalogState state;
    CHECK(state.current_category_name() == "All");
    CHECK(state.categories() == std::vector<std::string>{"All"});
    CHECK(!state.select_category_by_name("Recommended"));

    appstore::StoreApp recommended;
    recommended.id = "recommended";
    recommended.category = "Games";
    recommended.recommended = true;
    appstore::StoreApp utility;
    utility.id = "utility";
    utility.category = "Utilities";
    utility.categories = {"Utilities", "Calendar"};
    state.apps() = {recommended, utility};

    state.rebuild_visible();
    CHECK(state.visible().size() == 2);
    CHECK((state.selected_app() != nullptr && state.selected_app()->id == "recommended"));
    CHECK(state.apps()[0].recommended);
    CHECK(!state.apps()[1].recommended);

    state.select_default_category();
    state.rebuild_visible();
    CHECK(state.current_category_name() == "All");
    CHECK(state.visible().size() == 2);

    state.selected_index() = 99;
    state.rebuild_visible();
    CHECK(state.selected_index() == 1);
    CHECK((state.selected_app() != nullptr && state.selected_app()->id == "utility"));

    state.categories().push_back("Games");
    CHECK(state.select_category_by_name("Games"));
    state.rebuild_visible();
    CHECK(state.visible().size() == 1);
    CHECK(state.selected_index() == 0);

    state.categories().push_back("Calendar");
    CHECK(state.select_category_by_name("Calendar"));
    state.rebuild_visible();
    CHECK(state.visible().size() == 1);
    CHECK((state.selected_app() != nullptr && state.selected_app()->id == "utility"));
    state.apps()[0].installed = true;
    state.categories().push_back("Installed");
    state.apps()[1].categories.push_back("Installed");
    CHECK(state.select_category_by_name("Installed"));
    state.rebuild_visible();
    CHECK(state.visible().size() == 1);
    REQUIRE(state.selected_app() != nullptr);
    CHECK(state.selected_app()->id == "recommended");
    state.apps()[0].installed = false;
    state.rebuild_visible();
    CHECK((state.visible().empty() && !state.selected_app()));
}
