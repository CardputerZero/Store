/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_protocol.hpp"

TEST_CASE("parse_package_status reports idle, running, empty and error states")
{
    auto idle = appstore::parse_package_status("PACKAGE_IDLE\n");
    CHECK((idle.valid && !idle.running));

    auto running = appstore::parse_package_status("PACKAGE_RUNNING\tinstall\tdemo-package\n");
    CHECK((running.valid && running.running));

    auto with_other = appstore::parse_package_status("PACKAGE_IDLE\nPACKAGE_RUNNING\tinstall\tdemo\n");
    CHECK((with_other.valid && !with_other.running));

    auto empty = appstore::parse_package_status("");
    CHECK((!empty.valid && !empty.running));

    auto error = appstore::parse_package_status("ERROR\tpackage status check failed\n");
    CHECK((!error.valid && !error.running));
}
