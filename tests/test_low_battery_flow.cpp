/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/ui/low_battery_flow.hpp"

#include <cstdint>

TEST_CASE("low battery flow state transitions and shutdown countdown")
{
    using appstore_ui::LowBatteryFlow;
    using appstore_ui::LowBatteryWarning;

    LowBatteryFlow flow;
    flow.update(true, 5, false, 100);
    CHECK(flow.warning() == LowBatteryWarning::None);
    flow.update(true, 4, false, 200);
    CHECK(flow.warning() == LowBatteryWarning::Low);
    CHECK(!flow.confirm_shutdown(true, false, 60000));

    flow.update(true, 0, false, 1000);
    CHECK(flow.warning() == LowBatteryWarning::ShutdownCountdown);
    CHECK(flow.seconds_until_shutdown(1000) == 15);
    CHECK(flow.seconds_until_shutdown(15001) == 1);
    CHECK(!flow.confirm_shutdown(true, false, 15999));
    CHECK(flow.shutdown_due(16000));
    CHECK(flow.confirm_shutdown(true, false, 16000));
    CHECK(!flow.shutdown_due(16000));
    CHECK(!flow.confirm_shutdown(true, false, 17000));

    flow.update(true, 0, true, 18000);
    CHECK(flow.warning() == LowBatteryWarning::None);
    CHECK(!flow.confirm_shutdown(true, false, 60000));

    flow.update(true, 0, false, 20000);
    flow.update(true, 0, true, 30000);
    CHECK(flow.warning() == LowBatteryWarning::None);
    CHECK(!flow.confirm_shutdown(true, false, 40000));

    flow.update(true, 0, false, 50000);
    CHECK(flow.shutdown_due(65000));
    flow.update(true, 0, true, 65000);
    CHECK(!flow.shutdown_due(65000));
    CHECK(!flow.confirm_shutdown(true, false, 65000));

    flow.update(true, 0, false, UINT32_MAX - 5000u);
    CHECK(!flow.confirm_shutdown(true, false, 4999));
    CHECK(flow.confirm_shutdown(true, false, 9999));

    LowBatteryFlow unavailable_battery;
    unavailable_battery.update(true, 0, false, 1000);
    unavailable_battery.update(false, 0, false, 5000);
    CHECK(unavailable_battery.warning() == LowBatteryWarning::None);
    CHECK(!unavailable_battery.shutdown_due(16000));
    CHECK(!unavailable_battery.confirm_shutdown(false, false, 16000));

    flow.update(true, 4, false, 12000);
    flow.update(false, 80, true, 13000);
    CHECK(flow.warning() == LowBatteryWarning::None);
    flow.update(true, 80, false, 14000);
    CHECK(flow.warning() == LowBatteryWarning::None);

    flow.update(true, 0, false, 70000);
    flow.reset();
    CHECK(flow.warning() == LowBatteryWarning::None);
    CHECK(!flow.shutdown_due(90000));
}
