/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "horizontal_marquee.hpp"

TEST_CASE("horizontal_marquee")
{
    appstore_ui::HorizontalMarquee m;
    m.select("Long title", 100);
    CHECK(m.offset(2099, 300) == 0);
    CHECK(m.offset(3100, 300) == -40);
    m.select("Long title", 5100); // A status refresh must not restart reading.
    CHECK(m.offset(5100, 300) == -120);
    CHECK(m.offset(5100, 0) == 0);
    CHECK(m.offset(9600, 300) == -300); // Hold at the end...
    CHECK(m.offset(11599, 300) == -300);
    CHECK(m.offset(15350, 300) == -150); // ...then scroll back instead of jumping.
    CHECK(m.offset(19099, 300) == -1);
    CHECK(m.offset(19100, 300) == 0);
    CHECK(m.offset(21100, 300) == 0);
    appstore_ui::HorizontalMarquee clamped;
    clamped.select("Short", 0);
    CHECK(clamped.offset(2150, 4) == -2); // A tiny overflow still takes 300 ms.
    CHECK(clamped.offset(2300, 4) == -4);
    CHECK(clamped.offset(7000, 1000) == -500); // A huge one is capped at 10 s.
    m.select("Other app", 19000);
    CHECK(m.offset(20000, 300) == 0);
    m.select("Wrap", 0xfffffff0U);
    CHECK(m.offset(0x20U, 300) == 0);
    CHECK(m.offset(2990U, 300) == -40);
}
