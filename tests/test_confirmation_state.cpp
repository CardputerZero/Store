/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "confirmation_state.hpp"

TEST_CASE("confirmation state")
{
    appstore_ui::ConfirmationState state;
    state.begin("upgrade", "app-id");
    CHECK(state.focus() == 1);
    CHECK(state.action() == "upgrade");
    CHECK(state.app_id() == "app-id");
    CHECK(state.apply_plan("PLAN\tapp-id\tExample\t1.0\t12 MB\t80 MB\tlibfoo\t\n"));
    CHECK(state.lines().size() == 4);
    CHECK(state.lines()[0] == "Upgrade Example");
    CHECK(state.lines()[1] == "Store cannot verify this app is safe.");
    CHECK(state.lines()[3] == "Continuing means you accept all risks.");
    state.focus() = 1;
    state.reset();
    CHECK((state.action().empty() && state.app_id().empty() && state.lines().empty()));
    CHECK(state.focus() == 1);
    CHECK(!state.apply_plan("ERROR\tbad plan\n"));
}
