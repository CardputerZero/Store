/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_session_state.hpp"

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

TEST_CASE("appstore session state defaults and pending poll rules")
{
    appstore_ui::AppStoreSessionState state;
    CHECK(!state.sync.startup_active);
    CHECK(!state.sync.startup_failed);
    CHECK(state.sync.failure_focus == 0);
    CHECK(state.sync.animation_phase == -1);
    state.error.title = "Failed";
    state.error.message = "Message";
    state.error.detail = "Detail";
    state.error.clear();
    CHECK(state.error.title.empty());
    CHECK(state.error.message.empty());
    CHECK(state.error.detail.empty());
    CHECK(!state.should_poll_pending(false, false, 2000, 0));
    state.package_running = true;
    CHECK(state.should_poll_pending(false, false, 2000, 0));
    CHECK(state.should_poll_pending(false, false, 999, 0));
    CHECK(!state.should_poll_pending(false, false, 1500, 1000));
    CHECK(state.should_poll_pending(false, false, 2000, 1000));
    CHECK(!state.should_poll_pending(true, false, 2000, 0));
    CHECK(!state.should_poll_pending(false, true, 2000, 0));
    state.sync.startup_active = true;
    CHECK(!state.should_poll_pending(false, false, 2000, 0));
    state.sync.startup_active = false;
    state.screen = appstore_ui::Screen::StartupSync;
    CHECK(!state.should_poll_pending(false, false, 2000, 0));
    state.screen = appstore_ui::Screen::Home;
    CHECK(state.should_poll_pending(false, false, 2000, 0));
}
