/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "share_code_state.hpp"

TEST_CASE("share code state input and erase")
{
    appstore_ui::ShareCodeState state;
    state.open(1000);
    CHECK(state.input().empty());
    CHECK(!state.append('c', 1100));
    CHECK(state.append('c', 1250));
    CHECK(state.append('1', 1251));
    CHECK(state.input() == "c1");
    CHECK((state.erase_last() && state.input() == "c"));
    state.open(0xfffffff0U);
    CHECK(!state.append('c', 0x20U));
}
