/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_protocol.hpp"

#include <cassert>
#include <iostream>

int main()
{
    auto idle = appstore::parse_package_status("PACKAGE_IDLE\n");
    assert(idle.valid && !idle.running);

    auto running = appstore::parse_package_status("PACKAGE_RUNNING\tinstall\tdemo-package\n");
    assert(running.valid && running.running);

    auto with_other = appstore::parse_package_status("PACKAGE_IDLE\nPACKAGE_RUNNING\tinstall\tdemo\n");
    assert(with_other.valid && !with_other.running);

    auto empty = appstore::parse_package_status("");
    assert(!empty.valid && !empty.running);

    auto error = appstore::parse_package_status("ERROR\tpackage status check failed\n");
    assert(!error.valid && !error.running);

    std::cout << "package status parser tests passed\n";
}
