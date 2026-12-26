/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "system_status_state.hpp"

TEST_CASE("SystemStatusState::reset clears cached status fields")
{
    appstore_ui::SystemStatusState state;
    state.wifi.connected = 1;
    state.battery.valid = 1;
    state.battery.soc = 50;
    state.rendered_warning = appstore_ui::LowBatteryWarning::Low;
    state.refresh_tick = 100;
    state.reset();
    CHECK(!state.wifi.connected);
    CHECK(!state.battery.valid);
    CHECK(state.rendered_warning == appstore_ui::LowBatteryWarning::None);
    CHECK(state.refresh_tick == 0);
}
