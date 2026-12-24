/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_client.hpp"
#include <iostream>

int main()
{
    if (appstore::has_blocking_missing("root-write")) return 1;
    if (!appstore::has_blocking_missing("checksum")) return 2;
    if (appstore::missing_install_message("checksum") != "Registry checksum is required") return 3;
    if (appstore::missing_install_message("checksum-invalid") != "Registry checksum is invalid") return 4;
    if (appstore::missing_install_message("checksum,root-write") != "Registry checksum is required") return 5;
    std::cout << "install message tests passed\n";
    return 0;
}
