/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "exit_controller.hpp"

TEST_CASE("exit controller tracks exit request, workers and ESC hold")
{
    appstore_ui::ExitController state;
    state.reset();
    CHECK(!state.requested());
    state.request();
    CHECK(state.requested());
    state.worker_started();
    CHECK(state.worker_count() == 1);
    state.worker_finished();
    CHECK(state.worker_count() == 0);
    state.esc_pressed(100);
    CHECK(state.esc_released(200, 1200));
    state.esc_pressed(0xfffffff0U);
    CHECK(!state.consume_esc_hold(0x20U, 100));
    CHECK(state.consume_esc_hold(0x80U, 100));
    CHECK(!state.esc_released(0x90U, 100));
    state.esc_pressed(1000);
    CHECK(!state.consume_esc_hold(3999, appstore_ui::kEscLongPressMs));
    CHECK(state.consume_esc_hold(4000, appstore_ui::kEscLongPressMs));
    CHECK(!state.consume_esc_hold(4001, appstore_ui::kEscLongPressMs));
    CHECK(!state.esc_released(4100, appstore_ui::kEscLongPressMs));
}
