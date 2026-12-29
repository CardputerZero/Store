/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../../SDK/components/utilities/include/doctest.h"

#include "appstore_backend_bridge.hpp"
#include "appstore_client.hpp"

#include <functional>
#include <list>
#include <string>

namespace {
std::string g_backend_output;
}

eventpp::CallbackList<void(std::list<std::string>, std::function<void(int, std::string)>)>
    appstore_signal_backend_api;
eventpp::CallbackList<void(std::function<void(bool)>)> appstore_signal_sync_cancel;
eventpp::CallbackList<void(std::function<void(bool)>)> appstore_signal_package_cancel;

void init_appstore_backend_bridge()
{
    static bool registered = false;
    if (registered) return;
    registered = true;
    appstore_signal_backend_api.append(
        [](std::list<std::string>, std::function<void(int, std::string)> callback) {
            if (callback) callback(0, g_backend_output);
        });
}

namespace {

appstore::StoreApp make_app(const std::string &version, const std::string &installed_version)
{
    appstore::StoreApp app;
    app.id = "demo";
    app.name = "Demo";
    app.version = version;
    app.installed_version = installed_version;
    app.installed = true;
    app.installable = true;
    app.review_status = "approved";
    return app;
}

void expect_upgrade(const std::string &version, const std::string &installed_version)
{
    CHECK(appstore::can_upgrade_app(make_app(version, installed_version)));
}

void expect_no_upgrade(const std::string &version, const std::string &installed_version)
{
    CHECK(!appstore::can_upgrade_app(make_app(version, installed_version)));
}

}  // namespace

TEST_CASE("update checker")
{
    using namespace appstore;

    expect_no_upgrade("0.1.7", "0.1.7");
    expect_upgrade("0.2.0", "0.1.7");
    expect_no_upgrade("0.1.7", "0.2.0");
    expect_no_upgrade("0.1.7-2", "0.1.7-3");
    expect_upgrade("0.1.7-3", "0.1.7-2");
    expect_upgrade("0.1.6-10", "0.1.6-9");
    expect_no_upgrade("0.1.6-9", "0.1.6-10");
    expect_upgrade("1.9", "1.8");
    expect_upgrade("1.10", "1.9");
    expect_no_upgrade("1.9", "1.10");

    expect_upgrade("0.0.3", "0.0.3~dev0");
    expect_no_upgrade("0.0.3~dev0", "0.0.3");
    expect_upgrade("1.0", "1.0~");
    expect_no_upgrade("1.0~", "1.0");
    expect_upgrade("1.0~", "1.0~~");
    expect_upgrade("0.4.0", "0.4.0~beta1");
    expect_no_upgrade("0.4.0~beta1", "0.4.0");

    expect_upgrade("1:0.0.5~beta1", "0.0.5~beta1");
    expect_no_upgrade("0.0.5~beta1", "1:0.0.5~beta1");
    expect_upgrade("1:0.1-2", "0.1-2");
    expect_no_upgrade("0.1-2", "1:0.1-2");
    expect_no_upgrade("1:0.0.5~beta1", "1:0.0.5~beta1");
    expect_no_upgrade("0:1.0", "1.0");
    expect_no_upgrade("1.0", "0:1.0");
    expect_upgrade("10:1.0", "9:1.0");
    expect_no_upgrade("9:1.0", "10:1.0");
    expect_upgrade("+4:1.0", "3:1.0");
    expect_no_upgrade("+4:1.0", "4:1.0");
    expect_upgrade("0000000001:2.0", "1.0");
    expect_upgrade("2147483647:2.0", "1.0");
    expect_no_upgrade("2147483648:2.0", "1.0");
    expect_no_upgrade("12345678901:2.0", "1.0");
    expect_no_upgrade("99999999999:2.0", "1.0");
    expect_no_upgrade(" 1.0 ", "1.0");
    expect_upgrade(" 2.0 ", "1.0");
    expect_no_upgrade("2.0", " 2.0 ");
    expect_upgrade("\t2.0\t", "1.0");
    expect_no_upgrade(" \t2.0\t ", "2.0");
    expect_no_upgrade("\n2.0", "1.0");
    expect_no_upgrade("2.0\n", "1.0");
    expect_no_upgrade("\r2.0", "1.0");
    expect_no_upgrade("2.0\r", "1.0");
    expect_no_upgrade("\v2.0", "1.0");
    expect_no_upgrade("2.0\f", "1.0");
    expect_upgrade("1:1.0:2.0", "1:1.0:2");
    expect_no_upgrade("1:1.0:2", "1:1.0:2.0");
    expect_no_upgrade("1:1.0-2:3", "1:1.0-2");
    expect_no_upgrade("1:1.0-2", "1:1.0-2:3");

    expect_upgrade("0.3.0+m5stack1", "0.3.0");
    expect_no_upgrade("0.3.0", "0.3.0+m5stack1");
    expect_upgrade("2026.11.18+gita807f0", "2026.11.18");
    expect_no_upgrade("2026.11.18", "2026.11.18+gita807f0");

    expect_no_upgrade("1.0", "1.0-0");
    expect_no_upgrade("1.0-0", "1.0");
    expect_upgrade("1.0-1", "1.0");
    expect_no_upgrade("1.0", "1.0-1");
    expect_upgrade("1.0-1", "1.0-0");
    expect_upgrade("1.0", "1.0-0~1");
    expect_no_upgrade("1.0-0~1", "1.0");
    expect_no_upgrade("1.01", "1.1");
    expect_upgrade("1.0a", "1.0A");
    expect_no_upgrade("1.0A", "1.0a");

    expect_no_upgrade("", "1.0");
    expect_no_upgrade("1.0", "");
    expect_no_upgrade("", "");
    expect_no_upgrade("1.0 beta", "1.0");
    expect_no_upgrade("1.0", "1.0 beta");
    expect_no_upgrade("abc", "def");
    expect_no_upgrade("v1.0", "1.0");
    expect_no_upgrade("1.0", "v1.0");
    expect_no_upgrade(":1.0", "1.0");
    expect_no_upgrade("1a:2.0", "1.0");
    expect_no_upgrade("1:", "1.0");
    expect_no_upgrade("-1.0", "1.0");
    expect_no_upgrade("1.0-", "1.0");
    expect_no_upgrade("1.0", "1.0-");
    expect_no_upgrade("1:1.0-2:3", "1.0");
    expect_no_upgrade("1.0/2", "1.0");

    StoreApp app = make_app("2.0", "1.0");
    app.installed = false;
    CHECK(!can_upgrade_app(app));
    app = make_app("2.0", "1.0");
    app.installable = false;
    CHECK(!can_upgrade_app(app));
    app = make_app("2.0", "1.0");
    app.review_status = "pending";
    CHECK(!can_upgrade_app(app));
    app = make_app("2.0", "1.0");
    app.installable = false;
    app.review_status = "approved";
    CHECK(!can_upgrade_app(app));

    g_backend_output =
        "META\t1\t2 apps/1 registries\t80 MB\t/usr/share/APPLaunch\n"
        "CAT\tAll\n"
        "CAT\tInstalled\n"
        "CAT\tTools\n"
        "APP\t11111111-1111-1111-1111-111111111111\tOlder Catalog\t1.0\tTools\t1\t1\t12 MB\tDescription one\tAuthor\tsource\t\t\tODD1\tCN\t2026-12-01T00:00:00Z\tapproved\t1\t2.0\tTools\x1f" "Extra\tdemo-one\t2\t5\n"
        "APP\t22222222-2222-2222-2222-222222222222\tEpoch Catalog\t1:0.0.5~beta1\tTools\t1\t1\t12 MB\tDescription two\tAuthor\tsource\t\t\tODD2\tCN\t2026-12-01T00:00:00Z\tapproved\t1\t0.0.5~beta1\tTools\tdemo-two\t0\t0\n";
    const SummaryData data = load_summary(SortRule::Updated);
    CHECK((data.saw_meta && data.apps.size() == 2));
    const StoreApp *older = nullptr;
    const StoreApp *epoch = nullptr;
    for (const auto &entry : data.apps) {
        if (entry.id == "11111111-1111-1111-1111-111111111111") older = &entry;
        if (entry.id == "22222222-2222-2222-2222-222222222222") epoch = &entry;
    }
    REQUIRE(older != nullptr);
    REQUIRE(epoch != nullptr);
    CHECK((older->installed && older->installable && older->review_status == "approved"));
    CHECK((older->version == "1.0" && older->installed_version == "2.0"));
    CHECK((older->package == "demo-one" && older->permissions == 5));
    CHECK(!can_upgrade_app(*older));
    CHECK((epoch->version == "1:0.0.5~beta1" && epoch->installed_version == "0.0.5~beta1"));
    CHECK(can_upgrade_app(*epoch));
}
