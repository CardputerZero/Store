/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/interface/startup_network_flow.hpp"

TEST_CASE("startup network flow state machine")
{
    using namespace appstore;

    CHECK(startup_network_completion(false) == StartupNetworkCompletion::ENTER_HOME);
    CHECK(startup_network_completion(true) == StartupNetworkCompletion::STAY_FAILED);
    CHECK(startup_network_key_action(false, false) == StartupNetworkKeyAction::IGNORE);
    CHECK(startup_network_key_action(false, true) == StartupNetworkKeyAction::IGNORE);
    CHECK(startup_network_key_action(true, false) == StartupNetworkKeyAction::IGNORE);
    CHECK(startup_network_key_action(true, true) == StartupNetworkKeyAction::EXIT);
}
