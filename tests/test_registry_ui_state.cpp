/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "registry_ui_state.hpp"

TEST_CASE("registry UI state")
{
    using appstore::SharedRegistryStore;
    appstore_ui::RegistryUiState state;
    CHECK(state.region_code() == "auto");
    CHECK(state.registry_url() == SharedRegistryStore::kDefaultRegistryUrl);

    appstore::RegistryConfig legacy;
    legacy.region = "auto";
    legacy.active_region = "CN";
    legacy.entries.push_back({"https://custom.test", "Custom", "", "", "", "", "", true, false});
    legacy.entries.push_back({SharedRegistryStore::kDefaultRegistryUrl, "Old builtin",
                              "", "", "", "", "default", true, true});
    state.apply_config_hint(legacy);
    CHECK(state.active_region() == "CN");
    CHECK(state.registry_url() == SharedRegistryStore::kChinaRegistryUrl);
    legacy.region = "invalid";
    legacy.active_region = "invalid";
    state.apply_config_hint(legacy);
    CHECK((state.region_code() == "auto" && state.active_region() == "default"));
    CHECK(state.registry_url() == SharedRegistryStore::kDefaultRegistryUrl);

    CHECK(state.schedule_region("CN", 100));
    CHECK(state.region_label() == "China");
    CHECK(state.registry_url() == SharedRegistryStore::kChinaRegistryUrl);
    // A stale refresh must not replace the user's debounced selection.
    state.apply(appstore::RegistryData{});
    CHECK(state.region_code() == "CN");
    CHECK(!state.take_due_region(2099, 2000, false));
    CHECK(!state.take_due_region(2100, 2000, true));
    auto due = state.take_due_region(2100, 2000, false);
    CHECK((due && *due == "CN"));
    CHECK(!state.region_commit_pending());
    CHECK(state.adjacent_region(1) == "auto");
    CHECK(state.schedule_region("auto", 2200));
    CHECK(state.active_region() == "default");
    CHECK(state.registry_url() == SharedRegistryStore::kDefaultRegistryUrl);
    CHECK(state.take_due_region(4200, 2000, false));

    appstore::RegistryData data;
    data.region = {"auto", "Auto", "https://untrusted.test", "CN"};
    data.entries.push_back({"https://custom.test", "Custom", "", "", "", "Custom error", "", true, false});
    data.entries.push_back({SharedRegistryStore::kChinaRegistryUrl, "Hub", "", "", "",
                            "Mirror unavailable", "CN", true, true});
    state.apply(data);
    CHECK(state.registry_url() == SharedRegistryStore::kChinaRegistryUrl);
    CHECK(state.error() == "Mirror unavailable");
    data.region = {"default", "Wrong label", "https://untrusted.test", "CN"};
    state.apply(data);
    CHECK((state.active_region() == "default" && state.region_label() == "Default"));
    CHECK(state.registry_url() == SharedRegistryStore::kDefaultRegistryUrl);
    CHECK(state.error().empty());
}
