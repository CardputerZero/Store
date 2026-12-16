/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_session_state.hpp"

#include <cassert>
#include <iostream>

int main()
{
    appstore_ui::AppStoreSessionState state;
    assert(!state.sync.startup_active);
    assert(!state.sync.startup_failed);
    assert(state.sync.failure_focus == 0);
    assert(state.sync.animation_phase == -1);
    state.error.title = "Failed";
    state.error.message = "Message";
    state.error.detail = "Detail";
    state.error.clear();
    assert(state.error.title.empty());
    assert(state.error.message.empty());
    assert(state.error.detail.empty());
    assert(!state.should_poll_pending(false, false, 2000, 0));
    state.package_running = true;
    assert(state.should_poll_pending(false, false, 2000, 0));
    assert(state.should_poll_pending(false, false, 999, 0));
    assert(!state.should_poll_pending(false, false, 1500, 1000));
    assert(state.should_poll_pending(false, false, 2000, 1000));
    assert(!state.should_poll_pending(true, false, 2000, 0));
    assert(!state.should_poll_pending(false, true, 2000, 0));
    state.sync.startup_active = true;
    assert(!state.should_poll_pending(false, false, 2000, 0));
    state.sync.startup_active = false;
    state.screen = appstore_ui::Screen::StartupSync;
    assert(!state.should_poll_pending(false, false, 2000, 0));
    state.screen = appstore_ui::Screen::Home;
    assert(state.should_poll_pending(false, false, 2000, 0));
    std::cout << "appstore session state tests passed\n";
}
