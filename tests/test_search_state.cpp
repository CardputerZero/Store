/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "../main/ui/search_state.hpp"

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

TEST_CASE("SearchState submits, wraps selection and reports empty query")
{
    appstore_ui::SearchState state;
    std::vector<appstore::StoreApp> apps(3);
    apps[0].name = "Calculator";
    apps[1].name = "Card Game";
    apps[2].author = "Card Labs";

    state.input() = "calculator";
    CHECK(state.submit(apps) == 0);

    state.input() = "card";
    CHECK(!state.submit(apps));
    CHECK((state.results_active() && state.results().size() == 2));
    CHECK(state.selected_result() == 1);
    state.move_selection(1);
    CHECK(state.selected_result() == 2);
    state.move_selection(1);
    CHECK(state.selected_result() == 1);

    state.input().clear();
    CHECK(!state.submit(apps));
    CHECK(state.message() == "Type a search term first.");
}
