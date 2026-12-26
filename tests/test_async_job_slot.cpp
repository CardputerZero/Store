/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "../main/interface/async_job_slot.hpp"

#include <optional>
#include <string>

struct Request { std::string value; };
struct Result { int code = -1; std::string output; };

TEST_CASE("AsyncJobSlot start/finish/take_result lifecycle")
{
    appstore::AsyncJobSlot<Request, Result> slot;
    auto first = slot.start({"one"});
    REQUIRE(first);
    CHECK(slot.running());
    CHECK(!slot.start({"two"}));
    CHECK(slot.finish(first->generation, {0, "done"}));

    Request request;
    Result result;
    CHECK(slot.take_result(request, result));
    CHECK(request.value == "one");
    CHECK((result.code == 0 && result.output == "done"));

    auto active = slot.start_or_defer({"active"});
    REQUIRE(active);
    CHECK(slot.active_request());
    CHECK(slot.active_request()->value == "active");
    CHECK(!slot.start_or_defer({"deferred"}));
    CHECK(slot.finish(active->generation, {0, "active done"}));
    std::optional<Request> deferred;
    CHECK(slot.take_result(request, result, &deferred));
    CHECK(!slot.active_request());
    REQUIRE(deferred);
    CHECK(deferred->value == "deferred");

    auto stale = slot.start({"stale"});
    REQUIRE(stale);
    slot.cancel();
    auto current = slot.start({"current"});
    REQUIRE(current);
    CHECK(!slot.finish(stale->generation, {1, "stale result"}));
    CHECK(slot.finish(current->generation, {0, "current result"}));
    CHECK(slot.take_result(request, result));
    CHECK((request.value == "current" && result.output == "current result"));

    auto failed = slot.start({"failed"});
    REQUIRE(failed);
    slot.fail_start(failed->generation);
    CHECK(!slot.running());
}
