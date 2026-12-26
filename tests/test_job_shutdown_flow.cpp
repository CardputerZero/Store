/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"
#include "../main/interface/job_shutdown_flow.hpp"

using appstore_ui::ShutdownAction;
using appstore_ui::ShutdownJobPhase;
using appstore_ui::shutdown_action;

TEST_CASE("shutdown_action selection across job phases")
{
    CHECK(shutdown_action(false, false, false, false, ShutdownJobPhase::Idle) ==
          ShutdownAction::KeepRunning);
    CHECK(shutdown_action(true, false, false, false, ShutdownJobPhase::Idle) ==
          ShutdownAction::Ready);
    CHECK(shutdown_action(true, true, true, false, ShutdownJobPhase::Prepare) ==
          ShutdownAction::CancelPendingPrepare);
    CHECK(shutdown_action(true, true, false, false, ShutdownJobPhase::Prepare) ==
          ShutdownAction::CancelPrepare);
    CHECK(shutdown_action(true, true, false, true, ShutdownJobPhase::Prepare) ==
          ShutdownAction::KeepRunning);
    CHECK(shutdown_action(true, true, false, false, ShutdownJobPhase::Sudo) ==
          ShutdownAction::Ready);
    CHECK(shutdown_action(true, true, true, false, ShutdownJobPhase::Finalize) ==
          ShutdownAction::Ready);
}
