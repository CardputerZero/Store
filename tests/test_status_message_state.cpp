/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/ui/status_message_state.hpp"

TEST_CASE("status message state visibility and timeout")
{
    appstore_ui::StatusMessageState state;
    CHECK(!state.visible(10));

    state.value() = "Loading";
    CHECK(state.visible(100, 50));
    CHECK(state.visible(149, 50));
    CHECK(!state.visible(150, 50));
    CHECK(state.value().empty());

    state.value() = "First";
    CHECK(state.visible(200, 50));
    state.value() = "Second";
    CHECK(state.visible(240, 50));
    CHECK(state.visible(289, 50));
    CHECK(!state.visible(290, 50));

    state.value() = "Wrap";
    CHECK(state.visible(0xFFFFFFF0u, 32));
    CHECK(state.visible(0x0000000Fu, 32));
    CHECK(!state.visible(0x00000010u, 32));
}
