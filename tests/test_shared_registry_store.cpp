/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/interface/shared_registry_store.hpp"

#include <map>

TEST_CASE("shared registry store loads and saves normalized registry config")
{
    using appstore::SharedRegistryStore;
    std::map<std::string, std::string> values;
    bool saved = false;
    SharedRegistryStore store(
        [&](const std::string &key, const std::string &fallback) {
            auto found = values.find(key);
            return found == values.end() ? fallback : found->second;
        },
        [&](const std::string &key, const std::string &value) { values[key] = value; },
        [&]() { saved = true; });

    appstore::RegistryConfig loaded;
    CHECK(!store.load(loaded));
    values["appstore.registry.count"] = "2";
    values["appstore.registry.region"] = "auto";
    values["appstore.registry.active_region"] = "CN";
    values["appstore.registry.0.entry"] = "Custom\thttps://custom.test\t1\t0\tCN";
    values["appstore.registry.1.entry"] = "Spoofed\thttps://spoof.test\t0\t1\tdefault";
    REQUIRE(store.load(loaded));
    CHECK(loaded.region == "auto");
    CHECK(loaded.active_region == "CN");
    REQUIRE(loaded.entries.size() == 1);
    CHECK(loaded.entries[0].name == "CardputerZero Hub CN");
    CHECK(loaded.entries[0].url == SharedRegistryStore::kChinaRegistryUrl);
    CHECK((loaded.entries[0].enabled && loaded.entries[0].builtin));
    CHECK((store.save(loaded) && saved));
    CHECK(values["appstore.registry.count"] == "1");
    CHECK(values["appstore.registry.1.entry"].empty());

    for (const auto &mode : {"auto", "default", "CN", "US", ""}) {
        for (const auto &active : {"default", "CN", "custom", ""}) {
            appstore::RegistryConfig config;
            config.region = mode;
            config.active_region = active;
            CHECK(store.save(config));
            CHECK(store.load(loaded));
            const std::string expected_mode = std::string(mode) == "CN" ||
                std::string(mode) == "default" ? mode : "auto";
            const std::string expected_active = expected_mode == "auto"
                ? (std::string(active) == "CN" ? "CN" : "default") : expected_mode;
            CHECK((loaded.region == expected_mode && loaded.active_region == expected_active));
            CHECK((loaded.entries.size() == 1 && loaded.entries[0].region == expected_active));
            CHECK(loaded.entries[0].url == (expected_active == "CN"
                ? SharedRegistryStore::kChinaRegistryUrl : SharedRegistryStore::kDefaultRegistryUrl));
        }
    }
    values["appstore.registry.count"] = "0";
    values["appstore.registry.region"] = "CN";
    values["appstore.registry.active_region"] = "default";
    CHECK((store.load(loaded) && loaded.active_region == "CN"));
}
