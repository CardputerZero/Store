/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "../main/backend/appstore_install_report.hpp"
#include "json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef APPSTORE_USE_LIBCURL
#include <arpa/inet.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

int checks = 0;
constexpr const char *kHashA =
    "1cd3d7eabbf932632fa33dad1171eb2be51dbd961ae52276e5d43e67b5253027";
constexpr const char *kHashB =
    "a4eae71a9160a8ac95f477286e9d5f7bec8409a39fb7fc0c23ef55e4af014148";
constexpr const char *kOldHashA =
    "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3";
constexpr const char *kDemoUuid =
    "a0d1f132-016d-54f3-9a46-9eda6c93fb0a";
#define CHECK(condition)                                                                      \
    do {                                                                                      \
        ++checks;                                                                             \
        if (!(condition)) {                                                                   \
            std::cerr << "FAIL " << __LINE__ << ": " #condition "\n";                         \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

std::string read_file(const fs::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream contents;
    contents << input.rdbuf();
    return contents.str();
}

void write_file(const fs::path &path, const std::string &value)
{
    fs::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    output.close();
    CHECK(output.good());
}

std::string make_uuid_for(const std::string &seed)
{
    auto fnv = [](const std::string &text) {
        unsigned long long hash = 1469598103934665603ULL;
        for (unsigned char ch : text) {
            hash ^= ch;
            hash *= 1099511628211ULL;
        }
        return hash;
    };
    const unsigned long long high = fnv("cardputerzero-appstore-uuid:" + seed);
    const unsigned long long low = fnv("cardputerzero-appstore-uuid-low:" + seed);
    char buffer[33];
    std::snprintf(buffer, sizeof(buffer), "%016llx%016llx", high, low);
    std::string raw(buffer);
    raw[12] = '4';
    raw[16] = '8';
    return raw.substr(0, 8) + "-" + raw.substr(8, 4) + "-" + raw.substr(12, 4) +
           "-" + raw.substr(16, 4) + "-" + raw.substr(20, 12);
}

std::string record_uuid(const std::string &package)
{
    if (package == "demo-package") return kDemoUuid;
    return make_uuid_for(package);
}

void package_name_cases()
{
    using appstore::install_report::valid_debian_package_name;
    CHECK(valid_debian_package_name("ab"));
    CHECK(valid_debian_package_name("demo-package"));
    CHECK(valid_debian_package_name("libfoo2+bar.baz-1"));
    CHECK(valid_debian_package_name("a1"));
    CHECK(valid_debian_package_name(std::string(255, 'a')));
    CHECK(!valid_debian_package_name(""));
    CHECK(!valid_debian_package_name("a"));
    CHECK(!valid_debian_package_name("-abc"));
    CHECK(!valid_debian_package_name(".abc"));
    CHECK(!valid_debian_package_name("Abc"));
    CHECK(!valid_debian_package_name("demo_package"));
    CHECK(!valid_debian_package_name("demo package"));
    CHECK(!valid_debian_package_name("demo/package"));
    CHECK(!valid_debian_package_name(std::string(256, 'a')));
}

void report_url_cases()
{
    using appstore::install_report::is_production_endpoint;
    using appstore::install_report::normalize_report_url;
    using appstore::install_report::queue_entry_sendable;
    using appstore::install_report::resolve_configured_endpoint;
    std::string endpoint;
    // Default production endpoint must be verifiable without any network I/O.
    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    endpoint = "unchanged";
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    CHECK(!is_production_endpoint("https://localhost:8443/v1/installations"));
    CHECK(!is_production_endpoint("https://stats.cardputer.cc:4430/v1/installations"));
    CHECK(is_production_endpoint("https://stats.cardputer.cc:443/v1/installations"));
    CHECK(is_production_endpoint("https://stats.cardputer.cc:0443/v1/installations"));
    CHECK(is_production_endpoint("https://STATS.Cardputer.CC:00443/v1/installations"));
    CHECK(!queue_entry_sendable(endpoint, 0));
    CHECK(queue_entry_sendable(endpoint, 1));
    CHECK(queue_entry_sendable("https://localhost:8443/v1/installations", 0));
    CHECK(queue_entry_sendable("https://localhost:8443/v1/installations", 1));
    // Explicit empty override disables; invalid override disables and never
    // falls back to production.
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    endpoint = "unchanged";
    CHECK(!resolve_configured_endpoint(endpoint));
    CHECK(endpoint.empty());
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "http://localhost/v1/installations", 1);
    endpoint = "unchanged";
    CHECK(!resolve_configured_endpoint(endpoint));
    CHECK(endpoint.empty());
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://localhost:8443", 1);
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://LOCALHOST:8443", 1);
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://STATS.cardputer.cc", 1);
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://stats.cardputer.cc:443/v1/installations", 1);
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://STATS.CARDPUTER.CC:0443", 1);
    CHECK(resolve_configured_endpoint(endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    CHECK(!queue_entry_sendable(endpoint, 0));
    CHECK(queue_entry_sendable(endpoint, 1));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    CHECK(normalize_report_url("https://localhost:8443", endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    CHECK(normalize_report_url("https://localhost:8443/", endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    CHECK(normalize_report_url("https://localhost:08443/v1/installations", endpoint));
    CHECK(endpoint == "https://localhost:8443/v1/installations");
    CHECK(normalize_report_url("https://stats.cardputer.cc:0443/v1/installations", endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    CHECK(normalize_report_url("https://STATS.cardputer.cc:00443/", endpoint));
    CHECK(endpoint == "https://stats.cardputer.cc/v1/installations");
    CHECK(is_production_endpoint(endpoint));
    CHECK(normalize_report_url("https://installations.test/v1/installations", endpoint));
    CHECK(endpoint == "https://installations.test/v1/installations");
    CHECK(normalize_report_url("https://127.0.0.1:4443/v1/installations", endpoint));
    CHECK(endpoint == "https://127.0.0.1:4443/v1/installations");
    for (const char *bad : {"", "http://localhost/v1/installations",
                            "https://localhost/other", "https://localhost/v1/installations?x=1",
                            "https://localhost/v1/installations#fragment",
                            "https://user@localhost/v1/installations",
                            "https://localhost:0/v1/installations",
                            "https://localhost:99999/v1/installations",
                            "https://localhost:000443/v1/installations",
                            "https:///v1/installations", "https://local host/v1/installations",
                            "ftp://localhost/v1/installations", " HTTPS://localhost/v1/installations",
                            "https://localhost./v1/installations",
                            "https://-localhost/v1/installations",
                            "https://localhost../v1/installations"}) {
        endpoint = "unchanged";
        CHECK(!normalize_report_url(bad, endpoint));
        CHECK(endpoint.empty());
    }
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
}

void serial_cases()
{
    using appstore::install_report::parse_cpuinfo_serial;
    using appstore::install_report::parse_serial_text;
    std::string normalized;
    std::string raw("  AbCdEF0123456789 \r\n");
    raw.push_back('\0');
    CHECK(parse_serial_text(raw, normalized));
    CHECK(normalized == "abcdef0123456789");
    CHECK(parse_serial_text("\r\n\t0000000000000001\0", normalized));
    CHECK(normalized == "0000000000000001");
    for (const std::string &bad : {std::string(), std::string("1234"),
                                  std::string("00001234abcdef0"), std::string("00001234abcdef012"),
                                  std::string("0000000000000000"), std::string("00001234abcdefg1"),
                                  std::string("0000 1234abcdef0"), std::string("00001234ABCDEF0Z"),
                                  std::string("00001234\0abcdef0", 16),
                                  std::string("\0 00001234ABCDEF01\0", 19),
                                  std::string("\0" "00001234abcdef01", 17),
                                  std::string("ffffffffffffffff"), std::string("FFFFFFFFFFFFFFFF"),
                                  std::string("1111111111111111"), std::string("deadbeefdeadbeef"),
                                  std::string("0123456789abcdef"), std::string("1234567890abcdef"),
                                  std::string("deadbeefcafebabe"), std::string("00000000ffffffff")}) {
        CHECK(!parse_serial_text(bad, normalized));
        CHECK(normalized.empty());
    }
    CHECK(parse_cpuinfo_serial("Hardware\t: BCM2835\nSerial\t\t: 10000000ABCDEF01\n", normalized));
    CHECK(normalized == "10000000abcdef01");
    CHECK(parse_cpuinfo_serial("  Serial  : abcdEF0123456789 \n", normalized));
    CHECK(normalized == "abcdef0123456789");
    CHECK(!parse_cpuinfo_serial("Hardware\t: BCM2835\nRevision\t: 0000\n", normalized));
    CHECK(normalized.empty());
    CHECK(!parse_cpuinfo_serial("Serial\t: not-a-serial\n", normalized));
}

void hash_and_payload_cases()
{
    using appstore::install_report::build_install_payload;
    using appstore::install_report::device_hash_from_serial;
    using appstore::install_report::normalize_app_uuid;
    using appstore::install_report::valid_app_uuid;
    using appstore::install_report::sha256_hex;
    CHECK(sha256_hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_hex("") ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    // Independent Python hashlib vectors for
    // hex_lower(SHA256(UTF8("cardputerzero-store:device:v1:" + serial))).
    const std::string hash = device_hash_from_serial("00001234abcdef01");
    CHECK(hash == kHashA);
    CHECK(hash != kOldHashA);
    CHECK(hash != sha256_hex("00001234abcdef01"));
    CHECK(device_hash_from_serial("00000000deadbeef") == kHashB);
    CHECK(device_hash_from_serial("00001234ABCDEF01") == kHashA);
    CHECK(device_hash_from_serial("not-a-serial").empty());
    CHECK(valid_app_uuid(kDemoUuid));
    CHECK(!valid_app_uuid("A0D1F132-016D-54F3-9A46-9EDA6C93FB0A"));
    std::string normalized_uuid;
    CHECK(normalize_app_uuid("A0D1F132-016D-54F3-9A46-9EDA6C93FB0A",
                             normalized_uuid));
    CHECK(normalized_uuid == kDemoUuid);
    for (const char *bad_uuid : {
             "", "app-id", "a0d1f132016d54f39a469eda6c93fb0a",
             "a0d1f132-016d-54f3-9a46-9eda6c93fb0g",
             "a0d1f132-016d-54f3-9a46-9eda6c93fb0",
             "a0d1f132-016d-54f3-9a46-9eda6c93fb0aa",
             "00000000-0000-0000-0000-000000000000",
             "ffffffff-ffff-ffff-ffff-ffffffffffff",
             "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa",
             "../a0d1f132-016d-54f3-9a46-9eda6c93fb0a",
             "a0d1f132-016d-54f3-9a46-9eda6c93fb0/",
             "a0d1f132_016d_54f3_9a46_9eda6c93fb0a"}) {
        normalized_uuid = "unchanged";
        CHECK(!normalize_app_uuid(bad_uuid, normalized_uuid));
        CHECK(normalized_uuid.empty());
    }
    std::string embedded_nul = kDemoUuid;
    embedded_nul[5] = '\0';
    CHECK(!normalize_app_uuid(embedded_nul, normalized_uuid));
    std::string payload;
    CHECK(build_install_payload(hash, "demo-package", kDemoUuid, payload));
    CHECK(payload.size() <= 1024);
    CHECK(payload.find("00001234abcdef01") == std::string::npos);
    const json body = json::parse(payload);
    CHECK(body.is_object());
    CHECK(body.size() == 4);
    CHECK(body.contains("schema_version") && body["schema_version"].is_number_integer());
    CHECK(body["schema_version"].get<int>() == 1);
    CHECK(body.contains("device_hash") && body["device_hash"].is_string());
    CHECK(body["device_hash"].get<std::string>() == hash);
    CHECK(body.contains("package") && body["package"].is_string());
    CHECK(body["package"].get<std::string>() == "demo-package");
    CHECK(body.contains("uuid") && body["uuid"].is_string());
    CHECK(body["uuid"].get<std::string>() == kDemoUuid);
    CHECK(!body.contains("version"));
    std::string upper_payload;
    CHECK(build_install_payload(hash, "demo-package",
                                "A0D1F132-016D-54F3-9A46-9EDA6C93FB0A",
                                upper_payload));
    CHECK(json::parse(upper_payload)["uuid"].get<std::string>() == kDemoUuid);
    CHECK(!build_install_payload("EBCC6132FFEE6E8FC64D8E93722F796749C8234EDED33FC87F6813E317ADD2A3",
                                 "demo-package", kDemoUuid, payload));
    CHECK(!build_install_payload("abc", "demo-package", kDemoUuid, payload));
    CHECK(!build_install_payload(hash, "Bad_Package", kDemoUuid, payload));
    CHECK(!build_install_payload(hash, "demo-package", "app-id", payload));
    CHECK(!build_install_payload(hash, "demo-package", "", payload));
    CHECK(!build_install_payload(hash, "demo-package",
                                 "../a0d1f132-016d-54f3-9a46-9eda6c93fb0a",
                                 payload));
    CHECK(payload.empty());
}

void status_cases()
{
    using appstore::install_report::DeliveryOutcome;
    using appstore::install_report::classify_http_status;
    for (long status : {200L, 201L, 202L, 204L, 299L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Delivered);
    for (long status : {0L, 408L, 429L, 500L, 502L, 503L, 599L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Retry);
    CHECK(classify_http_status(403L) == DeliveryOutcome::Retry);
    for (long status : {301L, 302L, 307L, 400L, 401L, 404L, 409L, 413L, 415L, 422L})
        CHECK(classify_http_status(status) == DeliveryOutcome::Permanent);
}

void retry_after_cases()
{
    using appstore::install_report::parse_retry_after_header;
    const long long now = 1700000000LL;
    long long deadline = 0;
    CHECK(parse_retry_after_header("5", now, deadline));
    CHECK(deadline == now + 5);
    CHECK(parse_retry_after_header(" 010 ", now, deadline));
    CHECK(deadline == now + 10);
    CHECK(parse_retry_after_header("0", now, deadline));
    CHECK(deadline == now + 1);
    for (const std::string &bad :
         {std::string(), std::string("abc"), std::string("-1"), std::string("+5"),
          std::string("1.5"), std::string("5 seconds"), std::string(30, '9'),
          std::string("999999999999999999999999999999"), std::string("Sun, 32 Nov 2024 00:00:00 GMT"),
          std::string("Sun, 06 Nov 1994 25:00:00 GMT"), std::string("Sun, 06 Nov 1994 08:49:37 UTC")}) {
        deadline = -1;
        CHECK(!parse_retry_after_header(bad, now, deadline));
        CHECK(deadline == -1);
    }
    // 2015-10-21T07:28:00Z = 1445412480.
    CHECK(parse_retry_after_header("Wed, 21 Oct 2015 07:28:00 GMT", 1445412400LL, deadline));
    CHECK(deadline == 1445412480LL);
    // All three standard HTTP-date formats are accepted.
    CHECK(parse_retry_after_header("Sun, 06 Nov 1994 08:49:37 GMT", 760000000LL, deadline));
    CHECK(deadline == 784111777LL);
    CHECK(parse_retry_after_header("Sunday, 06-Nov-94 08:49:37 GMT", 760000000LL, deadline));
    CHECK(deadline == 784111777LL);
    CHECK(parse_retry_after_header("Sun Nov  6 08:49:37 1994", 760000000LL, deadline));
    CHECK(deadline == 784111777LL);
    // Arbitrary weekday names and month suffixes are not valid HTTP dates.
    for (const std::string &bad_date :
         {std::string("Bad, 01 JanXYZ 2099 00:00:00 GMT"),
          std::string("Bad, 01 Jan 2099 00:00:00 GMT"),
          std::string("Mon, 01 JanXYZ 2099 00:00:00 GMT"),
          std::string("Mon, 01 January 2099 00:00:00 GMT"),
          std::string("Funday, 01-Jan-99 00:00:00 GMT"),
          std::string("Mon, 1 Jan 2099 00:00:00 GMT"),
          std::string("Mon, 01 Jan 2099 00:00:00 UTC"),
          std::string("Sun NovX 6 08:49:37 1994")}) {
        deadline = -1;
        CHECK(!parse_retry_after_header(bad_date, 760000000LL, deadline));
        CHECK(deadline == -1);
    }
    // Expired date is invalid and must fall back to exponential backoff.
    CHECK(!parse_retry_after_header("Wed, 21 Oct 2015 07:28:00 GMT", 1445412480LL, deadline));
    CHECK(!parse_retry_after_header("Wed, 21 Oct 2015 07:28:00 GMT", 1800000000LL, deadline));
}

void backoff_cases()
{
    using appstore::install_report::retry_backoff_delay_seconds;
    // Production schedule: 30/120/600 then increasing, positive jitter,
    // capped at 12h.  Deterministic jitter_unit values prove the shared
    // calculation changes the delay and enforces the cap.
    CHECK(retry_backoff_delay_seconds(0, 43200, 0.0) == 0);
    CHECK(retry_backoff_delay_seconds(1, 43200, -1.0) == 30);
    CHECK(retry_backoff_delay_seconds(1, 43200, 0.0) == 30);
    CHECK(retry_backoff_delay_seconds(1, 43200, 0.5) == 33);
    CHECK(retry_backoff_delay_seconds(1, 43200, 1.0) == 36);
    CHECK(retry_backoff_delay_seconds(2, 43200, 0.0) == 120);
    CHECK(retry_backoff_delay_seconds(2, 43200, 0.5) == 132);
    CHECK(retry_backoff_delay_seconds(3, 43200, 0.0) == 600);
    CHECK(retry_backoff_delay_seconds(3, 43200, 0.5) == 660);
    CHECK(retry_backoff_delay_seconds(4, 43200, 0.0) == 1200);
    CHECK(retry_backoff_delay_seconds(4, 43200, 0.0) > 600);
    CHECK(retry_backoff_delay_seconds(10, 43200, 0.0) == 43200);
    // Jitter is capped at the 12h production maximum.
    CHECK(retry_backoff_delay_seconds(10, 43200, 0.5) == 43200);
    CHECK(retry_backoff_delay_seconds(10, 43200, 1.0) == 43200);
    CHECK(retry_backoff_delay_seconds(30, 43200, 1.0) == 43200);
    // A smaller explicit cap still applies deterministically.
    CHECK(retry_backoff_delay_seconds(3, 100, 0.5) == 100);
    CHECK(retry_backoff_delay_seconds(1, 20, 0.5) == 20);
}


std::string envelope_text(const json &entry)
{
    return json({{"schema_version", 1}, {"entries", json::array({entry})}}).dump(2) + "\n";
}

fs::path queue_dir_of(const fs::path &state)
{
    return state / "install-reports.d";
}

std::vector<fs::path> record_files(const fs::path &state)
{
    std::vector<fs::path> files;
    const fs::path dir = queue_dir_of(state);
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return files;
    for (const auto &item : fs::directory_iterator(dir)) {
        std::error_code fec;
        const std::string name = item.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        if (item.is_regular_file(fec) && !fec) files.push_back(item.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

json read_json_file(const fs::path &path)
{
    std::ifstream input(path);
    CHECK(static_cast<bool>(input));
    json value;
    input >> value;
    return value;
}

json read_record_entry(const fs::path &path)
{
    json root = read_json_file(path);
    CHECK(root["schema_version"] == 1);
    CHECK(root["entries"].is_array());
    CHECK(root["entries"].size() == 1);
    return root["entries"][0];
}

void write_record_file(const fs::path &state, const std::string &id, const json &entry,
                       mode_t mode = 0600)
{
    const fs::path dir = queue_dir_of(state);
    fs::create_directories(dir);
    const fs::path path = dir / (id + ".json");
    write_file(path, envelope_text(entry));
    CHECK(chmod(path.c_str(), mode) == 0);
}

json make_entry(const std::string &id, const std::string &package,
                const std::string &endpoint, int attempts = 0,
                long long next_attempt_at = 0, int hash_version = 1,
                const std::string &device_hash = kHashA)
{
    json entry = {{"id", id},
                  {"device_hash", device_hash},
                  {"package", package},
                  {"endpoint", endpoint},
                  {"attempts", attempts},
                  {"next_attempt_at", next_attempt_at}};
    if (hash_version > 0) entry["hash_version"] = hash_version;
    return entry;
}

std::vector<std::string> read_lines(const fs::path &path)
{
    std::vector<std::string> lines;
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

fs::path write_script(const fs::path &path, const std::string &content)
{
    write_file(path, content);
    CHECK(chmod(path.c_str(), 0755) == 0);
    return path;
}

void queue_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::record_successful_install;
    char temp[] = "/tmp/appstore-install-report-unit.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, " 00001234ABCDEF01 \n\0");
    const std::string original_endpoint = "https://localhost:8443/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");

    record_successful_install(state, "demo-package", kDemoUuid);
    auto files = record_files(state);
    CHECK(files.size() == 1);
    CHECK(files[0].filename().string() == std::string(kDemoUuid) + ".json");
    struct stat info {};
    CHECK(stat(files[0].c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    CHECK(files[0].parent_path().filename() == "install-reports.d");
    json entry = read_record_entry(files[0]);
    CHECK(entry.size() == 8);
    CHECK(entry["package"] == "demo-package");
    CHECK(entry["uuid"] == kDemoUuid);
    CHECK(entry["id"] == kDemoUuid);
    CHECK(entry["device_hash"] == kHashA);
    CHECK(entry["hash_version"] == 1);
    CHECK(entry["attempts"] == 0);
    CHECK(entry["next_attempt_at"] == 0);
    CHECK(entry["endpoint"] == original_endpoint);
    CHECK(files[0].filename().string() == entry["id"].get<std::string>() + ".json");
    CHECK(!fs::exists(state / "install-reports.json"));
    CHECK(!fs::exists(state / "install-reports.staged"));
    const std::string record_text = read_file(files[0]);
    CHECK(record_text.find("00001234abcdef01") == std::string::npos);
    CHECK(record_text.find("00001234ABCDEF01") == std::string::npos);
    const ino_t initial_inode = info.st_ino;
    for (const auto &item : fs::directory_iterator(queue_dir_of(state))) {
        CHECK(item.path().filename().string().find(".tmp.") == std::string::npos);
    }

    // Dedupe keeps the original file, id, attempts and deadline untouched.
    record_successful_install(state, "demo-package", kDemoUuid);
    files = record_files(state);
    CHECK(files.size() == 1);
    CHECK(stat(files[0].c_str(), &info) == 0);
    CHECK(info.st_ino == initial_inode);
    CHECK(read_file(files[0]) == record_text);
    record_successful_install(state, "other-package", record_uuid("other-package"));
    CHECK(record_files(state).size() == 2);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://unmatched.invalid/v1/installations", 1);
    // Same UUID path occupied by a record bound to another endpoint: never
    // overwrite or delete it; a different application can queue separately.
    record_successful_install(state, "demo-package", kDemoUuid);
    CHECK(record_files(state).size() == 2);
    record_successful_install(state, "endpoint-package", record_uuid("endpoint-package"));
    CHECK(record_files(state).size() == 3);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);

    record_successful_install(state, "Bad_Package", record_uuid("Bad_Package"));
    CHECK(record_files(state).size() == 3);
    write_file(serial_file, "0000000000000000");
    record_successful_install(state, "serial-package", record_uuid("serial-package"));
    CHECK(record_files(state).size() == 3);
    fs::remove(serial_file);
    record_successful_install(state, "serial-package", record_uuid("serial-package"));
    CHECK(record_files(state).size() == 3);
    write_file(serial_file, "00001234abcdef01");

    const fs::path disabled_state = root / "disabled-state";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    CHECK(record_files(disabled_state).empty());
    CHECK(!fs::exists(disabled_state / "install-reports.json"));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "http://localhost:8443/v1/installations", 1);
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    CHECK(record_files(disabled_state).empty());
    unsetenv("M5APPSTORE_INSTALL_REPORT_URL");
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    CHECK(record_files(disabled_state).empty());
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://stats.cardputer.cc:443/v1/installations", 1);
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    flush_pending_reports(disabled_state);
    CHECK(record_files(disabled_state).empty());
    CHECK(!fs::exists(disabled_state / "install-reports.json"));
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://STATS.CARDPUTER.CC:0443", 1);
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    flush_pending_reports(disabled_state);
    CHECK(record_files(disabled_state).empty());
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://stats.cardputer.cc:00443/v1/installations", 1);
    record_successful_install(disabled_state, "demo-package", kDemoUuid);
    CHECK(record_files(disabled_state).empty());
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);

    const fs::path diagnostic_log = state / "install-reports.diagnostics.log";
    CHECK(fs::exists(diagnostic_log));
    struct stat diagnostic_info {};
    CHECK(stat(diagnostic_log.c_str(), &diagnostic_info) == 0);
    CHECK((diagnostic_info.st_mode & 0777) == 0600);
    const std::string diagnostic_text = read_file(diagnostic_log);
    CHECK(diagnostic_text.find("install-report") != std::string::npos);
    CHECK(diagnostic_text.find("serial") != std::string::npos);
    CHECK(diagnostic_text.find("00001234abcdef01") == std::string::npos);
    CHECK(diagnostic_text.find("00001234ABCDEF01") == std::string::npos);
    CHECK(diagnostic_text.find(kHashA) == std::string::npos);

    // Flush for a different endpoint must not rewrite unrelated records.
    const fs::path noop_state = root / "noop-state";
    flush_pending_reports(noop_state);
    CHECK(record_files(noop_state).empty());
    CHECK(!fs::exists(noop_state / "install-reports.json"));
    files = record_files(state);
    std::vector<std::string> before_contents;
    std::vector<ino_t> before_inodes;
    for (const auto &file : files) {
        before_contents.push_back(read_file(file));
        CHECK(stat(file.c_str(), &info) == 0);
        before_inodes.push_back(info.st_ino);
    }
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://other.invalid/v1/installations", 1);
    flush_pending_reports(state);
    files = record_files(state);
    CHECK(files.size() == before_contents.size());
    for (size_t i = 0; i < files.size(); ++i) {
        CHECK(read_file(files[i]) == before_contents[i]);
        CHECK(stat(files[i].c_str(), &info) == 0);
        CHECK(info.st_ino == before_inodes[i]);
    }
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);

    // Legacy aggregate queue + staged migration is lossless, idempotent and
    // leaves unrelated/invalid staged files untouched.
    const fs::path legacy_state = root / "legacy-state";
    fs::create_directories(legacy_state);
    const json legacy_main = {
        {"schema_version", 1},
        {"entries",
         json::array(
             {make_entry("legacy-entry", "legacy-package", original_endpoint, 2,
                         4102444800LL, 0, kOldHashA),
              make_entry("legacy-v1", "legacy-v1-package", original_endpoint, 1, 0, 1),
              make_entry("legacy-old-endpoint", "legacy-other",
                         "https://unmatched.invalid/v1/installations", 0, 0, 0,
                         kOldHashA)})}};
    write_file(legacy_state / "install-reports.json", legacy_main.dump(2) + "\n");
    const fs::path staged_dir = legacy_state / "install-reports.staged";
    write_file(staged_dir / "staged-dup.json",
               envelope_text(make_entry("staged-dup", "legacy-v1-package",
                                        original_endpoint, 0, 0, 1)));
    write_file(staged_dir / "staged-new.json",
               envelope_text(make_entry("staged-new", "staged-package",
                                        original_endpoint, 0, 0, 1)));
    write_file(staged_dir / "notes.txt", "keep");
    write_file(staged_dir / "partial-event.json.tmp.1.0", "{\"partial\":");
    write_file(staged_dir / "bad-event.json", "{\"schema_version\":1,\"entries\":[");
    record_successful_install(legacy_state, "fresh-package",
                              record_uuid("fresh-package"));
    CHECK(!fs::exists(legacy_state / "install-reports.json"));
    files = record_files(legacy_state);
    CHECK(files.size() == 5);
    const json migrated_legacy = read_record_entry(queue_dir_of(legacy_state) / "legacy-entry.json");
    CHECK(migrated_legacy["device_hash"] == kOldHashA);
    CHECK(migrated_legacy["attempts"] == 2);
    CHECK(migrated_legacy["next_attempt_at"] == 4102444800LL);
    CHECK(!migrated_legacy.contains("hash_version"));
    CHECK(migrated_legacy["endpoint"] == original_endpoint);
    const json migrated_v1 = read_record_entry(queue_dir_of(legacy_state) / "legacy-v1.json");
    CHECK(migrated_v1["attempts"] == 1);
    CHECK(migrated_v1["hash_version"] == 1);
    const json migrated_old_ep =
        read_record_entry(queue_dir_of(legacy_state) / "legacy-old-endpoint.json");
    CHECK(migrated_old_ep["endpoint"] == "https://unmatched.invalid/v1/installations");
    CHECK(migrated_old_ep["device_hash"] == kOldHashA);
    CHECK(!migrated_old_ep.contains("hash_version"));
    CHECK(fs::exists(queue_dir_of(legacy_state) / "staged-new.json"));
    CHECK(!fs::exists(queue_dir_of(legacy_state) / "staged-dup.json"));
    CHECK(!fs::exists(staged_dir / "staged-dup.json"));
    CHECK(!fs::exists(staged_dir / "staged-new.json"));
    CHECK(read_file(staged_dir / "notes.txt") == "keep");
    CHECK(read_file(staged_dir / "partial-event.json.tmp.1.0") == "{\"partial\":");
    CHECK(read_file(staged_dir / "bad-event.json") == "{\"schema_version\":1,\"entries\":[");
    bool saw_fresh = false;
    for (const auto &file : record_files(legacy_state)) {
        const json item = read_record_entry(file);
        if (item["package"] == "fresh-package") {
            saw_fresh = true;
            CHECK(item["uuid"] == record_uuid("fresh-package"));
            CHECK(item["id"] == item["uuid"]);
            CHECK(file.filename().string() == item["uuid"].get<std::string>() + ".json");
            CHECK(item["device_hash"] == kHashA);
            CHECK(item["hash_version"] == 1);
        }
    }
    CHECK(saw_fresh);

    // Interrupted migration: an already-published per-record file is reused
    // without overwriting its id/attempts/deadline, while remaining legacy
    // entries still migrate and the old aggregate is cleared only after all
    // records are durable.
    const fs::path interrupt_state = root / "interrupt-state";
    const json preexisting = make_entry("legacy-entry", "legacy-package",
                                        original_endpoint, 2, 4102444800LL, 0,
                                        kOldHashA);
    write_record_file(interrupt_state, "legacy-entry", preexisting);
    const std::string preexisting_text =
        read_file(queue_dir_of(interrupt_state) / "legacy-entry.json");
    write_file(interrupt_state / "install-reports.json",
               json({{"schema_version", 1},
                     {"entries", json::array({preexisting,
                                              make_entry("legacy-second", "second-package",
                                                         original_endpoint, 0, 0, 1)})}})
                   .dump(2) +
                   "\n");
    record_successful_install(interrupt_state, "fresh-package",
                              record_uuid("fresh-package"));
    CHECK(!fs::exists(interrupt_state / "install-reports.json"));
    CHECK(read_file(queue_dir_of(interrupt_state) / "legacy-entry.json") == preexisting_text);
    CHECK(record_files(interrupt_state).size() == 3);
    CHECK(fs::exists(queue_dir_of(interrupt_state) / "legacy-second.json"));

    // Corrupt legacy queue is preserved byte-for-byte and no request or
    // overwrite happens; new independent events still persist.
    const fs::path corrupt_legacy_state = root / "corrupt-legacy";
    fs::create_directories(corrupt_legacy_state);
    const std::string corrupt_bytes = "{\"schema_version\":1,\"entries\":[\n";
    write_file(corrupt_legacy_state / "install-reports.json", corrupt_bytes);
    record_successful_install(corrupt_legacy_state, "corrupt-package",
                              record_uuid("corrupt-package"));
    CHECK(read_file(corrupt_legacy_state / "install-reports.json") == corrupt_bytes);
    CHECK(record_files(corrupt_legacy_state).size() == 1);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://unmatched.invalid/v1/installations", 1);
    flush_pending_reports(corrupt_legacy_state);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    CHECK(read_file(corrupt_legacy_state / "install-reports.json") == corrupt_bytes);
    CHECK(record_files(corrupt_legacy_state).size() == 1);

    // Concurrent writers publish independent files with unique ids and no
    // aggregate mirror.
    const fs::path concurrent_state = root / "concurrent-state";
    std::vector<std::thread> threads;
    for (int thread = 0; thread < 6; ++thread) {
        threads.emplace_back([&, thread]() {
            for (int index = 0; index < 5; ++index)
                record_successful_install(
                    concurrent_state,
                    "demo-" + std::to_string(thread) + "-" + std::to_string(index),
                    record_uuid("demo-" + std::to_string(thread) + "-" +
                                std::to_string(index)));
        });
    }
    for (auto &thread : threads) thread.join();
    files = record_files(concurrent_state);
    CHECK(files.size() == 30);
    CHECK(!fs::exists(concurrent_state / "install-reports.json"));
    CHECK(!fs::exists(concurrent_state / "install-reports.staged"));
    std::set<std::string> ids;
    for (const auto &file : files) {
        const json item = read_record_entry(file);
        ids.insert(item["id"].get<std::string>());
        CHECK(item["uuid"].is_string() && item["id"] == item["uuid"]);
        CHECK(file.filename().string() == item["uuid"].get<std::string>() + ".json");
        CHECK(item["device_hash"] == kHashA);
        CHECK(item["hash_version"] == 1);
        CHECK(item["endpoint"] == original_endpoint);
        CHECK(file.filename().string() == item["id"].get<std::string>() + ".json");
        struct stat mode_info {};
        CHECK(stat(file.c_str(), &mode_info) == 0);
        CHECK((mode_info.st_mode & 0777) == 0600);
    }
    CHECK(ids.size() == 30);

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void lock_conflict_and_quarantine_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::record_successful_install;
    char temp[] = "/tmp/appstore-install-report-staging.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, " 00001234ABCDEF01 \n");
    const std::string original_endpoint = "https://localhost:8443/v1/installations";
    const std::string unmatched_endpoint = "https://unmatched.invalid/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", original_endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    const fs::path state = root / "state";
    fs::create_directories(state);
    const fs::path lock_path = state / "install-reports.lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(lock_fd >= 0);
    CHECK(flock(lock_fd, LOCK_EX | LOCK_NB) == 0);
    const auto started = std::chrono::steady_clock::now();
    record_successful_install(state, "staged-package",
                              record_uuid("staged-package"));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(elapsed_ms >= 150);
    CHECK(elapsed_ms < 800);
    CHECK(!fs::exists(state / "install-reports.json"));
    CHECK(!fs::exists(state / "install-reports.staged"));
    auto files = record_files(state);
    CHECK(files.size() == 1);
    struct stat info {};
    CHECK(stat(files[0].c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);
    const std::string staged_text = read_file(files[0]);
    CHECK(staged_text.find("00001234abcdef01") == std::string::npos);
    CHECK(staged_text.find("00001234ABCDEF01") == std::string::npos);
    const json staged_entry = read_record_entry(files[0]);
    CHECK(staged_entry.size() == 8);
    CHECK(staged_entry["package"] == "staged-package");
    CHECK(staged_entry["uuid"] == record_uuid("staged-package"));
    CHECK(staged_entry["id"] == staged_entry["uuid"]);
    CHECK(staged_entry["endpoint"] == original_endpoint);
    CHECK(staged_entry["device_hash"] == kHashA);
    CHECK(staged_entry["hash_version"] == 1);
    CHECK(staged_entry["attempts"] == 0);
    CHECK(staged_entry["next_attempt_at"] == 0);
    CHECK(files[0].filename().string() == staged_entry["id"].get<std::string>() + ".json");
    CHECK(files[0].filename().string() ==
          record_uuid("staged-package") + ".json");

    // Lock-busy duplicate dedupe and independent additional event persistence.
    record_successful_install(state, "staged-package",
                              record_uuid("staged-package"));
    CHECK(record_files(state).size() == 1);
    record_successful_install(state, "staged-other",
                              record_uuid("staged-other"));
    CHECK(record_files(state).size() == 2);
    CHECK(flock(lock_fd, LOCK_UN) == 0);
    ::close(lock_fd);
    record_successful_install(state, "staged-package",
                              record_uuid("staged-package"));
    CHECK(record_files(state).size() == 2);
    CHECK(read_file(files[0]) == staged_text);

    // Dedupe preserves an existing backed-off UUID record without rewriting
    // it, while an old legacy same-package record (no uuid) never suppresses a
    // new UUID event.
    const fs::path dedupe_state = root / "dedupe-state";
    const json backed_off =
        make_entry("main-backed-off", "dedupe-package", original_endpoint, 2,
                   4102444800LL, 1);
    write_record_file(dedupe_state, "main-backed-off", backed_off);
    const fs::path dedupe_path = queue_dir_of(dedupe_state) / "main-backed-off.json";
    const std::string dedupe_before = read_file(dedupe_path);
    record_successful_install(dedupe_state, "dedupe-package",
                              record_uuid("dedupe-package"));
    CHECK(read_file(dedupe_path) == dedupe_before);
    CHECK(record_files(dedupe_state).size() == 2);
    const json new_uuid_entry =
        read_record_entry(queue_dir_of(dedupe_state) /
                          (record_uuid("dedupe-package") + ".json"));
    CHECK(new_uuid_entry["uuid"] == record_uuid("dedupe-package"));
    const fs::path uuid_backoff_state = root / "uuid-backoff-state";
    const std::string backoff_uuid = record_uuid("backoff-package");
    write_record_file(uuid_backoff_state, backoff_uuid,
                      json{{"id", backoff_uuid},
                           {"uuid", backoff_uuid},
                           {"device_hash", kHashA},
                           {"package", "backoff-package"},
                           {"endpoint", original_endpoint},
                           {"attempts", 2},
                           {"next_attempt_at", 4102444800LL},
                           {"hash_version", 1}});
    const fs::path uuid_backoff_path =
        queue_dir_of(uuid_backoff_state) / (backoff_uuid + ".json");
    const std::string uuid_backoff_before = read_file(uuid_backoff_path);
    record_successful_install(uuid_backoff_state, "backoff-package",
                              backoff_uuid);
    CHECK(record_files(uuid_backoff_state).size() == 1);
    CHECK(read_file(uuid_backoff_path) == uuid_backoff_before);

    // Corrupt records, symlinks, temp files and unrelated entries are rejected:
    // corrupt records are quarantined with diagnostics, other files remain.
    const fs::path quarantine_state = root / "quarantine-state";
    const json nonmatching =
        make_entry("valid-id", "valid-package", original_endpoint, 0, 0, 1);
    write_record_file(quarantine_state, "valid-id", nonmatching);
    const fs::path qdir = queue_dir_of(quarantine_state);
    write_file(qdir / "bad-id.json", "{\"schema_version\":1,\"entries\":[");
    const fs::path outside = root / "outside.json";
    write_file(outside, envelope_text(nonmatching));
    CHECK(::symlink(outside.c_str(), (qdir / "symlink-id.json").c_str()) == 0);
    write_file(qdir / ".hidden.tmp.1", "partial");
    write_file(qdir / "notes.txt", "keep");
    fs::create_directories(qdir / "dir-id.json");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    flush_pending_reports(quarantine_state);
    const fs::path rejected = quarantine_state / "install-reports.rejected";
    CHECK(fs::exists(rejected / "bad-id.json"));
    CHECK(!fs::exists(qdir / "bad-id.json"));
    CHECK(read_file(rejected / "bad-id.json") ==
          "{\"schema_version\":1,\"entries\":[");
    CHECK(fs::exists(qdir / "valid-id.json"));
    CHECK(fs::is_symlink(qdir / "symlink-id.json"));
    CHECK(read_file(qdir / ".hidden.tmp.1") == "partial");
    CHECK(read_file(qdir / "notes.txt") == "keep");
    CHECK(fs::is_directory(qdir / "dir-id.json"));
    CHECK(read_file(outside) == envelope_text(nonmatching));
    CHECK(fs::exists(quarantine_state / "install-reports.diagnostics.log"));
    const std::string quarantine_diag =
        read_file(quarantine_state / "install-reports.diagnostics.log");
    CHECK(quarantine_diag.find("install-report") != std::string::npos);
    CHECK(quarantine_diag.find(kHashA) == std::string::npos);

    // Invalid queued record (bad package/hash) is quarantined without HTTP.
    const fs::path invalid_state = root / "invalid-state";
    write_record_file(invalid_state, "invalid-id",
                      make_entry("invalid-id", "Bad_Package", unmatched_endpoint,
                                 0, 0, 1));
    flush_pending_reports(invalid_state);
    CHECK(!fs::exists(queue_dir_of(invalid_state) / "invalid-id.json"));
    CHECK(fs::exists(invalid_state / "install-reports.rejected" / "invalid-id.json"));

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void timer_tick_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::record_successful_install;
    using appstore::install_report::run_install_report_tick;
    char temp[] = "/tmp/appstore-install-report-tick.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, "00001234abcdef01");
    const std::string endpoint = "https://localhost:8443/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    const fs::path fake_log = root / "systemctl.log";
    const fs::path fake = write_script(
        root / "fake-systemctl",
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> '" +
            fake_log.string() +
            "'\n"
            "exit 0\n");
    setenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL", fake.c_str(), 1);

    // Empty boot scan stops the timer once.
    run_install_report_tick(state);
    auto calls = read_lines(fake_log);
    CHECK(calls.size() == 1);
    CHECK(calls[0] == "--user --no-block stop appstore.timer");
    CHECK(!fs::exists(state / "install-reports.json"));

    // Future deadline is retryable: tick must not stop the timer or send.
    const fs::path future_state = root / "future-state";
    write_record_file(future_state, "future-id",
                      make_entry("future-id", "future-package", endpoint, 1,
                                 4102444800LL, 1));
    const std::string future_before =
        read_file(queue_dir_of(future_state) / "future-id.json");
    fs::remove(fake_log);
    run_install_report_tick(future_state);
    CHECK(!fs::exists(fake_log));
    CHECK(read_file(queue_dir_of(future_state) / "future-id.json") == future_before);

    // Lock busy must not stop the timer.
    const fs::path busy_state = root / "busy-state";
    fs::create_directories(busy_state);
    const int busy_lock = ::open((busy_state / "install-reports.lock").c_str(),
                                 O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    CHECK(busy_lock >= 0);
    CHECK(flock(busy_lock, LOCK_EX | LOCK_NB) == 0);
    fs::remove(fake_log);
    run_install_report_tick(busy_state);
    CHECK(!fs::exists(fake_log));
    CHECK(flock(busy_lock, LOCK_UN) == 0);
    ::close(busy_lock);

    // Transport failure updates attempts/deadline once and does not stop;
    // an immediate second tick does not resend before the backoff deadline.
    const fs::path retry_state = root / "retry-state";
    const std::string retry_uuid = record_uuid("retry-package");
    write_record_file(retry_state, retry_uuid,
                      json{{"id", retry_uuid},
                           {"uuid", retry_uuid},
                           {"device_hash", kHashA},
                           {"package", "retry-package"},
                           {"endpoint", endpoint},
                           {"attempts", 0},
                           {"next_attempt_at", 0},
                           {"hash_version", 1}});
    fs::remove(fake_log);
    const auto before = static_cast<long long>(std::time(nullptr));
    run_install_report_tick(retry_state);
    const auto after = static_cast<long long>(std::time(nullptr));
    const json retried =
        read_record_entry(queue_dir_of(retry_state) / (retry_uuid + ".json"));
    CHECK(retried["id"] == retry_uuid);
    CHECK(retried["uuid"] == retry_uuid);
    CHECK(retried["attempts"] == 1);
    const long long next = retried["next_attempt_at"].get<long long>();
    CHECK(next >= before + 30);
    CHECK(next <= after + 37);
    CHECK(!fs::exists(fake_log));
    run_install_report_tick(retry_state);
    const json retried_again =
        read_record_entry(queue_dir_of(retry_state) / (retry_uuid + ".json"));
    CHECK(retried_again["uuid"] == retry_uuid);
    CHECK(retried_again["attempts"] == 1);
    CHECK(retried_again["next_attempt_at"] == next);
    CHECK(!fs::exists(fake_log));

    // Stop-race: an event published during stop is detected by the post-stop
    // recheck and restarts the timer.
    const fs::path race_state = root / "race-state";
    const fs::path race_log = root / "race-systemctl.log";
    const fs::path race_dir = queue_dir_of(race_state);
    const std::string race_record = envelope_text(
        make_entry("race-id", "race-package", endpoint, 0, 0, 1));
    const fs::path race_fake = write_script(
        root / "race-systemctl",
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> '" +
            race_log.string() +
            "'\n"
            "if [ \"$3\" = \"stop\" ]; then\n"
            "  mkdir -p '" +
            race_dir.string() +
            "'\n"
            "  cat > '" +
            (race_dir / "race-id.json").string() +
            "' <<'EOF'\n" +
            race_record +
            "EOF\n"
            "  chmod 600 '" +
            (race_dir / "race-id.json").string() +
            "'\n"
            "fi\n"
            "exit 0\n");
    setenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL", race_fake.c_str(), 1);
    run_install_report_tick(race_state);
    auto race_calls = read_lines(race_log);
    CHECK(race_calls.size() == 2);
    CHECK(race_calls[0] == "--user --no-block stop appstore.timer");
    CHECK(race_calls[1] == "--user --no-block start appstore.timer");
    CHECK(fs::exists(race_dir / "race-id.json"));

    // A tick that completes all work stops the timer only after processing.
    const fs::path done_state = root / "done-state";
    write_record_file(done_state, "done-id",
                      make_entry("done-id", "done-package", endpoint, 0, 0, 1));
    const fs::path done_fake = write_script(
        root / "done-systemctl",
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> '" +
            fake_log.string() +
            "'\n"
        "exit 0\n");
    fs::remove(fake_log);
    setenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL", done_fake.c_str(), 1);
    run_install_report_tick(done_state);
    const json done_entry =
        read_record_entry(queue_dir_of(done_state) / "done-id.json");
    CHECK(done_entry["attempts"] == 1);
    CHECK(!fs::exists(fake_log));  // retry remains queued with future deadline

    // Custom endpoint/state without the isolated systemctl seam never invokes
    // systemctl; flush fallback still works for non-production endpoints.
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");
    const fs::path fallback_state = root / "fallback-state";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "https://unmatched.invalid/v1/installations", 1);
    record_successful_install(fallback_state, "fallback-package",
                              record_uuid("fallback-package"));
    CHECK(record_files(fallback_state).size() == 1);
    CHECK(!fs::exists(fallback_state / "install-reports.rejected"));

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

bool unreadable_file_fault_enforceable(const fs::path &directory)
{
    const fs::path probe =
        directory / (".unreadable-probe-" + std::to_string(static_cast<long>(::getpid())));
    write_file(probe, "probe");
    CHECK(chmod(probe.c_str(), 0000) == 0);
    const int fd = ::open(probe.c_str(), O_RDONLY | O_CLOEXEC);
    const bool enforced = fd < 0;
    if (fd >= 0) ::close(fd);
    chmod(probe.c_str(), 0600);
    std::error_code ignored;
    fs::remove(probe, ignored);
    return enforced;
}

void storage_merge_and_directory_cases()
{
    using appstore::install_report::flush_pending_reports;
    using appstore::install_report::run_install_report_tick;
    char temp[] = "/tmp/appstore-install-report-storage.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const std::string endpoint = "https://localhost:8443/v1/installations";
    const std::string unmatched_endpoint =
        "https://unmatched.invalid/v1/installations";
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
    setenv("M5APPSTORE_INSTALL_REPORT_URL", unmatched_endpoint.c_str(), 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);

    // Locked scan merges same-key duplicate files idempotently while keeping
    // the primary record's id and valid retry schedule; other endpoints,
    // hash_version variants and packages stay isolated.
    const fs::path merge_state = root / "merge-state";
    write_record_file(merge_state, "dup-a",
                      make_entry("dup-a", "dup-package", endpoint, 2,
                                 4102444800LL, 1));
    write_record_file(merge_state, "dup-b",
                      make_entry("dup-b", "dup-package", endpoint, 0, 0, 1));
    write_record_file(merge_state, "other-endpoint",
                      make_entry("other-endpoint", "dup-package",
                                 unmatched_endpoint, 0, 0, 1));
    write_record_file(merge_state, "old-version",
                      make_entry("old-version", "dup-package", endpoint, 0, 0, 0));
    write_record_file(merge_state, "other-package",
                      make_entry("other-package", "other-package", endpoint, 0, 0, 1));
    flush_pending_reports(merge_state);
    auto files = record_files(merge_state);
    CHECK(files.size() == 4);
    CHECK(!fs::exists(queue_dir_of(merge_state) / "dup-b.json"));
    CHECK(fs::exists(queue_dir_of(merge_state) / "dup-a.json"));
    CHECK(fs::exists(queue_dir_of(merge_state) / "other-endpoint.json"));
    CHECK(fs::exists(queue_dir_of(merge_state) / "old-version.json"));
    CHECK(fs::exists(queue_dir_of(merge_state) / "other-package.json"));
    const json kept =
        read_record_entry(queue_dir_of(merge_state) / "dup-a.json");
    CHECK(kept["id"] == "dup-a");
    CHECK(kept["attempts"] == 2);
    CHECK(kept["next_attempt_at"] == 4102444800LL);
    // A second scan is a no-op for the merged record.
    flush_pending_reports(merge_state);
    CHECK(record_files(merge_state).size() == 4);
    CHECK(read_record_entry(queue_dir_of(merge_state) / "dup-a.json") == kept);

    // Queue directory symlink is refused: external records are neither sent
    // nor deleted and the timer is not stopped.
    const fs::path fake_log = root / "systemctl.log";
    const fs::path fake = write_script(
        root / "fake-systemctl",
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> '" +
            fake_log.string() +
            "'\n"
            "exit 0\n");
    setenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL", fake.c_str(), 1);
    const fs::path external_queue = root / "external-queue";
    write_record_file(external_queue, "external-id",
                      make_entry("external-id", "external-package", endpoint, 0, 0, 1));
    const fs::path external_queue_path = queue_dir_of(external_queue) / "external-id.json";
    const std::string external_queue_text = read_file(external_queue_path);
    const fs::path queue_symlink_state = root / "queue-symlink-state";
    fs::create_directories(queue_symlink_state);
    CHECK(::symlink(queue_dir_of(external_queue).c_str(),
                    queue_dir_of(queue_symlink_state).c_str()) == 0);
    fs::remove(fake_log);
    run_install_report_tick(queue_symlink_state);
    CHECK(read_file(external_queue_path) == external_queue_text);
    CHECK(record_files(external_queue).size() == 1);
    CHECK(read_lines(fake_log).empty());
    flush_pending_reports(queue_symlink_state);
    CHECK(read_file(external_queue_path) == external_queue_text);

    // Legacy staged directory symlink and rejected quarantine directory
    // symlink are refused without touching external files.
    const fs::path external_staged = root / "external-staged";
    write_file(external_staged / "staged-external.json",
               envelope_text(make_entry("staged-external", "staged-package",
                                        endpoint, 0, 0, 1)));
    const std::string staged_external_text =
        read_file(external_staged / "staged-external.json");
    const fs::path staged_symlink_state = root / "staged-symlink-state";
    fs::create_directories(staged_symlink_state);
    CHECK(::symlink(external_staged.c_str(),
                    (staged_symlink_state / "install-reports.staged").c_str()) == 0);
    fs::remove(fake_log);
    run_install_report_tick(staged_symlink_state);
    CHECK(read_file(external_staged / "staged-external.json") == staged_external_text);
    CHECK(read_lines(fake_log).empty());
    flush_pending_reports(staged_symlink_state);
    CHECK(read_file(external_staged / "staged-external.json") == staged_external_text);

    const fs::path external_rejected = root / "external-rejected";
    write_file(external_rejected / "sentinel.txt", "keep");
    const fs::path rejected_symlink_state = root / "rejected-symlink-state";
    write_file(queue_dir_of(rejected_symlink_state) / "corrupt-id.json",
               "{\"schema_version\":1,\"entries\":[");
    CHECK(::symlink(external_rejected.c_str(),
                    (rejected_symlink_state / "install-reports.rejected").c_str()) == 0);
    fs::remove(fake_log);
    run_install_report_tick(rejected_symlink_state);
    CHECK(read_file(queue_dir_of(rejected_symlink_state) / "corrupt-id.json") ==
          "{\"schema_version\":1,\"entries\":[");
    CHECK(read_file(external_rejected / "sentinel.txt") == "keep");
    CHECK(!fs::exists(external_rejected / "corrupt-id.json"));
    CHECK(read_lines(fake_log).empty());
    CHECK(read_file(rejected_symlink_state / "install-reports.diagnostics.log")
              .find("install-report") != std::string::npos);

    // A single unreadable record preserves that file and keeps the timer
    // active/unsent for it, while other normal records are still processed.
    const fs::path unreadable_state = root / "unreadable-state";
    write_record_file(unreadable_state, "normal-one",
                      make_entry("normal-one", "normal-one-package", endpoint, 0, 0, 1));
    write_record_file(unreadable_state, "normal-two",
                      make_entry("normal-two", "normal-two-package", endpoint, 0, 0, 1));
    write_record_file(unreadable_state, "locked-file",
                      make_entry("locked-file", "locked-package", endpoint, 0, 0, 1));
    const fs::path locked_path = queue_dir_of(unreadable_state) / "locked-file.json";
    CHECK(chmod(locked_path.c_str(), 0000) == 0);
    struct stat locked_info {};
    CHECK(stat(locked_path.c_str(), &locked_info) == 0);
    const ino_t locked_inode = locked_info.st_ino;
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    if (unreadable_file_fault_enforceable(queue_dir_of(unreadable_state))) {
        fs::remove(fake_log);
        run_install_report_tick(unreadable_state);
        const json normal_one =
            read_record_entry(queue_dir_of(unreadable_state) / "normal-one.json");
        const json normal_two =
            read_record_entry(queue_dir_of(unreadable_state) / "normal-two.json");
        CHECK(normal_one["attempts"] == 1);
        CHECK(normal_two["attempts"] == 1);
        CHECK(fs::exists(locked_path));
        CHECK(stat(locked_path.c_str(), &locked_info) == 0);
        CHECK((locked_info.st_mode & 0777) == 0000);
        CHECK(locked_info.st_ino == locked_inode);
        CHECK(read_lines(fake_log).empty());
        CHECK(read_file(unreadable_state / "install-reports.diagnostics.log")
                  .find("unreadable") != std::string::npos);
        // Once readable again, the preserved record is processed on the next
        // tick without blocking or resending the other records.
        CHECK(chmod(locked_path.c_str(), 0600) == 0);
        run_install_report_tick(unreadable_state);
        const json locked_entry =
            read_record_entry(queue_dir_of(unreadable_state) / "locked-file.json");
        CHECK(locked_entry["attempts"] == 1);
        const json normal_one_after =
            read_record_entry(queue_dir_of(unreadable_state) / "normal-one.json");
        CHECK(normal_one_after["attempts"] == 1);
        CHECK(normal_one_after["next_attempt_at"] ==
              normal_one["next_attempt_at"]);
        CHECK(read_lines(fake_log).empty());
    } else {
        std::cout << "SCENARIO storage_unreadable_skipped permission not enforceable uid="
                  << static_cast<long>(::geteuid()) << "\n";
    }
    chmod(locked_path.c_str(), 0600);

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void uuid_storage_and_occupancy_cases()
{
    using appstore::install_report::record_successful_install;
    using appstore::install_report::run_install_report_tick;
    char temp[] = "/tmp/appstore-install-report-uuid.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, "00001234abcdef01");
    const std::string endpoint = "https://localhost:8443/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL");

    // Uppercase UUIDs normalize to canonical lowercase in filename and fields.
    const fs::path upper_state = root / "upper-state";
    record_successful_install(upper_state, "upper-package",
                              "A0D1F132-016D-54F3-9A46-9EDA6C93FB0A");
    auto files = record_files(upper_state);
    CHECK(files.size() == 1);
    CHECK(files[0].filename().string() == std::string(kDemoUuid) + ".json");
    const json upper_entry = read_record_entry(files[0]);
    CHECK(upper_entry["id"] == kDemoUuid);
    CHECK(upper_entry["uuid"] == kDemoUuid);

    // Same UUID path occupied by a valid record for another package/endpoint:
    // never overwrite or delete it, skip the new event with a redacted
    // diagnostic and never create a random-suffix file.
    const fs::path occupied_state = root / "occupied-state";
    const json occupied_entry = {{"id", kDemoUuid},
                                 {"uuid", kDemoUuid},
                                 {"device_hash", kHashA},
                                 {"package", "occupied-package"},
                                 {"endpoint", endpoint},
                                 {"attempts", 3},
                                 {"next_attempt_at", 4102444800LL},
                                 {"hash_version", 1}};
    write_record_file(occupied_state, kDemoUuid, occupied_entry);
    const fs::path occupied_path =
        queue_dir_of(occupied_state) / (std::string(kDemoUuid) + ".json");
    const std::string occupied_before = read_file(occupied_path);
    record_successful_install(occupied_state, "new-package", kDemoUuid);
    CHECK(record_files(occupied_state).size() == 1);
    CHECK(read_file(occupied_path) == occupied_before);
    CHECK(read_file(occupied_state / "install-reports.diagnostics.log")
              .find("uuid record path occupied") != std::string::npos);

    // Symlink occupant is refused without following/replacing/deleting it.
    const fs::path symlink_state = root / "symlink-state";
    const std::string symlink_uuid = record_uuid("symlink-package");
    const fs::path symlink_target = root / "outside-report.json";
    write_file(symlink_target, "outside-keep");
    fs::create_directories(queue_dir_of(symlink_state));
    CHECK(::symlink(symlink_target.c_str(),
                    (queue_dir_of(symlink_state) /
                     (symlink_uuid + ".json")).c_str()) == 0);
    record_successful_install(symlink_state, "symlink-package",
                              symlink_uuid);
    CHECK(fs::is_symlink(queue_dir_of(symlink_state) /
                         (symlink_uuid + ".json")));
    CHECK(read_file(symlink_target) == "outside-keep");
    CHECK(fs::exists(symlink_state / "install-reports.diagnostics.log"));

    // Corrupt occupant at the UUID path is preserved byte-for-byte in the
    // rejected quarantine, after which the new valid event publishes.
    const fs::path corrupt_state = root / "corrupt-occupant";
    const std::string corrupt_uuid = record_uuid("corrupt-occupant-package");
    const std::string corrupt_bytes = "{\"schema_version\":1,\"entries\":[";
    write_file(queue_dir_of(corrupt_state) / (corrupt_uuid + ".json"),
               corrupt_bytes);
    record_successful_install(corrupt_state, "corrupt-occupant-package",
                              corrupt_uuid);
    const fs::path corrupt_rejected =
        corrupt_state / "install-reports.rejected" / (corrupt_uuid + ".json");
    CHECK(fs::exists(corrupt_rejected));
    CHECK(read_file(corrupt_rejected) == corrupt_bytes);
    files = record_files(corrupt_state);
    CHECK(files.size() == 1);
    CHECK(files[0].filename().string() == corrupt_uuid + ".json");
    const json recovered = read_record_entry(files[0]);
    CHECK(recovered["uuid"] == corrupt_uuid);
    CHECK(recovered["package"] == "corrupt-occupant-package");

    // UUID filename/content mismatches and invalid UUID types/values are
    // quarantined with original bytes preserved.
    const fs::path mismatch_state = root / "uuid-mismatch";
    const std::string file_uuid = record_uuid("mismatch-file");
    const std::string other_uuid = record_uuid("mismatch-other");
    const std::string mismatch_a = envelope_text(
        json{{"id", file_uuid},
             {"uuid", other_uuid},
             {"device_hash", kHashA},
             {"package", "mismatch-package"},
             {"endpoint", endpoint},
             {"attempts", 0},
             {"next_attempt_at", 0},
             {"hash_version", 1}});
    write_file(queue_dir_of(mismatch_state) / (file_uuid + ".json"), mismatch_a);
    const std::string missing_field_uuid = record_uuid("missing-field");
    const std::string missing_field_text = envelope_text(
        make_entry(missing_field_uuid, "missing-field-package", endpoint, 0, 0, 1));
    write_file(queue_dir_of(mismatch_state) /
                   (missing_field_uuid + ".json"),
               missing_field_text);
    const std::string invalid_uuid_id = record_uuid("invalid-uuid-value");
    const std::string invalid_uuid_text = envelope_text(
        json{{"id", invalid_uuid_id},
             {"uuid", "../escape"},
             {"device_hash", kHashA},
             {"package", "invalid-uuid-package"},
             {"endpoint", endpoint},
             {"attempts", 0},
             {"next_attempt_at", 0},
             {"hash_version", 1}});
    write_file(queue_dir_of(mismatch_state) /
                   (invalid_uuid_id + ".json"),
               invalid_uuid_text);
    const std::string wrong_type_id = record_uuid("wrong-type-uuid");
    const std::string wrong_type_text = envelope_text(
        json{{"id", wrong_type_id},
             {"uuid", 42},
             {"device_hash", kHashA},
             {"package", "wrong-type-package"},
             {"endpoint", endpoint},
             {"attempts", 0},
             {"next_attempt_at", 0},
             {"hash_version", 1}});
    write_file(queue_dir_of(mismatch_state) /
                   (wrong_type_id + ".json"),
               wrong_type_text);
    run_install_report_tick(mismatch_state);
    CHECK(record_files(mismatch_state).empty());
    const fs::path rejected_dir = mismatch_state / "install-reports.rejected";
    CHECK(read_file(rejected_dir / (file_uuid + ".json")) == mismatch_a);
    CHECK(read_file(rejected_dir / (missing_field_uuid + ".json")) ==
          missing_field_text);
    CHECK(read_file(rejected_dir / (invalid_uuid_id + ".json")) ==
          invalid_uuid_text);
    CHECK(read_file(rejected_dir / (wrong_type_id + ".json")) ==
          wrong_type_text);

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

#ifdef APPSTORE_USE_LIBCURL
std::atomic<int> g_curl_easy_init_calls{0};
std::atomic<int> g_curl_easy_cleanup_calls{0};
std::atomic<int> g_curl_slist_append_calls{0};
std::atomic<int> g_curl_slist_free_calls{0};
std::atomic<int> g_curl_setopt_calls{0};
std::atomic<int> g_curl_multi_init_calls{0};
std::atomic<int> g_curl_multi_cleanup_calls{0};
std::atomic<int> g_curl_multi_add_handle_calls{0};
std::atomic<int> g_curl_multi_perform_calls{0};
std::atomic<int> g_curl_multi_poll_calls{0};
std::atomic<int> g_fail_curl_easy_init{0};
std::atomic<int> g_fail_curl_slist_append_at_call{0};
std::atomic<int> g_fail_curl_setopt_option{-1};
std::atomic<int> g_fail_curl_multi_init{0};
std::atomic<int> g_fail_curl_multi_add_handle{0};
std::atomic<bool> g_fail_curl_multi_poll{false};
std::atomic<bool> g_force_curl_multi_perform_running{false};

void reset_curl_transport_test_state()
{
    g_curl_easy_init_calls = 0;
    g_curl_easy_cleanup_calls = 0;
    g_curl_slist_append_calls = 0;
    g_curl_slist_free_calls = 0;
    g_curl_setopt_calls = 0;
    g_curl_multi_init_calls = 0;
    g_curl_multi_cleanup_calls = 0;
    g_curl_multi_add_handle_calls = 0;
    g_curl_multi_perform_calls = 0;
    g_curl_multi_poll_calls = 0;
    g_fail_curl_easy_init = 0;
    g_fail_curl_slist_append_at_call = 0;
    g_fail_curl_setopt_option = -1;
    g_fail_curl_multi_init = 0;
    g_fail_curl_multi_add_handle = 0;
    g_fail_curl_multi_poll = false;
    g_force_curl_multi_perform_running = false;
}


extern "C" {
CURL *__real_curl_easy_init(void);
void __real_curl_easy_cleanup(CURL *handle);
struct curl_slist *__real_curl_slist_append(struct curl_slist *list, const char *data);
void __real_curl_slist_free_all(struct curl_slist *list);
CURLcode __real_curl_easy_setopt(CURL *handle, CURLoption option, ...);
CURLM *__real_curl_multi_init(void);
CURLMcode __real_curl_multi_cleanup(CURLM *multi_handle);
CURLMcode __real_curl_multi_add_handle(CURLM *multi_handle, CURL *easy_handle);
CURLMcode __real_curl_multi_perform(CURLM *multi_handle, int *running_handles);
CURLMcode __real_curl_multi_poll(CURLM *multi_handle, struct curl_waitfd extra_fds[],
                                 unsigned int extra_nfds, int timeout_ms, int *numfds);

CURL *__wrap_curl_easy_init(void)
{
    ++g_curl_easy_init_calls;
    if (g_fail_curl_easy_init.load() > 0) {
        --g_fail_curl_easy_init;
        return nullptr;
    }
    return __real_curl_easy_init();
}

void __wrap_curl_easy_cleanup(CURL *handle)
{
    ++g_curl_easy_cleanup_calls;
    __real_curl_easy_cleanup(handle);
}

struct curl_slist *__wrap_curl_slist_append(struct curl_slist *list, const char *data)
{
    const int call = ++g_curl_slist_append_calls;
    const int fail_at = g_fail_curl_slist_append_at_call.load();
    if (fail_at > 0 && call == fail_at) {
        g_fail_curl_slist_append_at_call = 0;
        return nullptr;
    }
    return __real_curl_slist_append(list, data);
}

void __wrap_curl_slist_free_all(struct curl_slist *list)
{
    ++g_curl_slist_free_calls;
    __real_curl_slist_free_all(list);
}

CURLcode __wrap_curl_easy_setopt(CURL *handle, CURLoption option, ...)
{
    ++g_curl_setopt_calls;
    if (g_fail_curl_setopt_option.load() == static_cast<int>(option)) {
        g_fail_curl_setopt_option = -1;
        return CURLE_FAILED_INIT;
    }
    va_list args;
    va_start(args, option);
    CURLcode result = CURLE_OK;
    switch (option) {
        case CURLOPT_URL:
        case CURLOPT_POSTFIELDS:
#if LIBCURL_VERSION_NUM >= 0x075500
        case CURLOPT_PROTOCOLS_STR:
        case CURLOPT_REDIR_PROTOCOLS_STR:
#endif
        case CURLOPT_USERAGENT:
        case CURLOPT_CAINFO:
            result = __real_curl_easy_setopt(handle, option, va_arg(args, char *));
            break;
        case CURLOPT_POST:
        case CURLOPT_POSTFIELDSIZE:
        case CURLOPT_NOSIGNAL:
        case CURLOPT_FOLLOWLOCATION:
        case CURLOPT_MAXREDIRS:
        case CURLOPT_SSL_VERIFYPEER:
        case CURLOPT_SSL_VERIFYHOST:
        case CURLOPT_CONNECTTIMEOUT_MS:
        case CURLOPT_TIMEOUT_MS:
#if LIBCURL_VERSION_NUM < 0x075500
        case CURLOPT_PROTOCOLS:
        case CURLOPT_REDIR_PROTOCOLS:
#endif
            result = __real_curl_easy_setopt(handle, option, va_arg(args, long));
            break;
        case CURLOPT_HTTPHEADER:
            result = __real_curl_easy_setopt(handle, option,
                                             va_arg(args, struct curl_slist *));
            break;
        case CURLOPT_WRITEFUNCTION:
        case CURLOPT_HEADERFUNCTION:
            result = __real_curl_easy_setopt(
                handle, option, va_arg(args, curl_write_callback));
            break;
        case CURLOPT_WRITEDATA:
        case CURLOPT_HEADERDATA:
            result = __real_curl_easy_setopt(handle, option, va_arg(args, void *));
            break;
        default:
            result = CURLE_UNKNOWN_OPTION;
            break;
    }
    va_end(args);
    return result;
}

CURLM *__wrap_curl_multi_init(void)
{
    ++g_curl_multi_init_calls;
    if (g_fail_curl_multi_init.load() > 0) {
        --g_fail_curl_multi_init;
        return nullptr;
    }
    return __real_curl_multi_init();
}

CURLMcode __wrap_curl_multi_cleanup(CURLM *multi_handle)
{
    ++g_curl_multi_cleanup_calls;
    return __real_curl_multi_cleanup(multi_handle);
}

CURLMcode __wrap_curl_multi_add_handle(CURLM *multi_handle, CURL *easy_handle)
{
    ++g_curl_multi_add_handle_calls;
    if (g_fail_curl_multi_add_handle.load() > 0) {
        --g_fail_curl_multi_add_handle;
        return CURLM_INTERNAL_ERROR;
    }
    return __real_curl_multi_add_handle(multi_handle, easy_handle);
}

CURLMcode __wrap_curl_multi_perform(CURLM *multi_handle, int *running_handles)
{
    ++g_curl_multi_perform_calls;
    if (g_force_curl_multi_perform_running.load()) {
        if (running_handles) *running_handles = 1;
        return CURLM_OK;
    }
    return __real_curl_multi_perform(multi_handle, running_handles);
}

CURLMcode __wrap_curl_multi_poll(CURLM *multi_handle, struct curl_waitfd extra_fds[],
                                 unsigned int extra_nfds, int timeout_ms, int *numfds)
{
    ++g_curl_multi_poll_calls;
    if (g_fail_curl_multi_poll.load()) return CURLM_INTERNAL_ERROR;
    return __real_curl_multi_poll(multi_handle, extra_fds, extra_nfds, timeout_ms, numfds);
}

}  // extern "C"


void write_transport_queue(const fs::path &state, const std::string &endpoint)
{
    write_record_file(state, "transport-entry",
                      make_entry("transport-entry", "transport-pkg", endpoint, 0, 0, 1));
}

void check_transport_failure_persisted(const fs::path &state, const std::string &label,
                                       long long before, long long after)
{
    using appstore::install_report::flush_pending_reports;
    (void)label;
    const fs::path record_path = queue_dir_of(state) / "transport-entry.json";
    json entry = read_record_entry(record_path);
    CHECK(entry["attempts"] == 1);
    const long long next = entry["next_attempt_at"].get<long long>();
    CHECK(next >= before + 30);
    CHECK(next <= after + 37);
    const int easy_init_before = g_curl_easy_init_calls.load();
    const long long attempts_before = entry["attempts"].get<long long>();
    const std::string before_text = read_file(record_path);
    flush_pending_reports(state);
    CHECK(g_curl_easy_init_calls.load() == easy_init_before);
    CHECK(read_file(record_path) == before_text);
    const json unchanged = read_record_entry(record_path);
    CHECK(unchanged["attempts"] == attempts_before);
    CHECK(unchanged["next_attempt_at"] == next);
}

void curl_transport_failure_case()
{
    using appstore::install_report::flush_pending_reports;
    char temp[] = "/tmp/appstore-install-report-transport.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    fs::create_directories(state);

    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 8) == 0);
    socklen_t length = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    const std::string endpoint =
        "https://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) +
        "/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    // 1. curl_easy_init failure: retryable failure, not cancellation.
    reset_curl_transport_test_state();
    write_transport_queue(state, endpoint);
    g_fail_curl_easy_init = 1;
    long long before = static_cast<long long>(std::time(nullptr));
    flush_pending_reports(state);
    long long after = static_cast<long long>(std::time(nullptr));
    CHECK(g_curl_easy_init_calls.load() == 1);
    CHECK(g_curl_easy_cleanup_calls.load() == 0);
    CHECK(g_curl_multi_add_handle_calls.load() == 0);
    CHECK(g_curl_multi_perform_calls.load() == 0);
    check_transport_failure_persisted(state, "easy_init", before, after);

    // 2. curl_multi_init failure cleans headers and easy handle.
    reset_curl_transport_test_state();
    write_transport_queue(state, endpoint);
    g_fail_curl_multi_init = 1;
    before = static_cast<long long>(std::time(nullptr));
    flush_pending_reports(state);
    after = static_cast<long long>(std::time(nullptr));
    CHECK(g_curl_easy_init_calls.load() == 1);
    CHECK(g_curl_slist_append_calls.load() == 2);
    CHECK(g_curl_slist_free_calls.load() == 1);
    CHECK(g_curl_easy_cleanup_calls.load() == 1);
    CHECK(g_curl_multi_init_calls.load() == 1);
    CHECK(g_curl_multi_cleanup_calls.load() == 0);
    CHECK(g_curl_multi_add_handle_calls.load() == 0);
    check_transport_failure_persisted(state, "multi_init", before, after);

    // 3. curl_multi_add_handle failure cleans all allocated resources.
    reset_curl_transport_test_state();
    write_transport_queue(state, endpoint);
    g_fail_curl_multi_add_handle = 1;
    before = static_cast<long long>(std::time(nullptr));
    flush_pending_reports(state);
    after = static_cast<long long>(std::time(nullptr));
    CHECK(g_curl_easy_init_calls.load() == 1);
    CHECK(g_curl_slist_free_calls.load() == 1);
    CHECK(g_curl_easy_cleanup_calls.load() == 1);
    CHECK(g_curl_multi_init_calls.load() == 1);
    CHECK(g_curl_multi_cleanup_calls.load() == 1);
    CHECK(g_curl_multi_add_handle_calls.load() == 1);
    CHECK(g_curl_multi_perform_calls.load() == 0);
    check_transport_failure_persisted(state, "multi_add", before, after);

    // 4. Header allocation failures clean up and never send a partial request.
    for (int fail_call : {1, 2}) {
        reset_curl_transport_test_state();
        write_transport_queue(state, endpoint);
        g_fail_curl_slist_append_at_call = fail_call;
        before = static_cast<long long>(std::time(nullptr));
        flush_pending_reports(state);
        after = static_cast<long long>(std::time(nullptr));
        CHECK(g_curl_easy_init_calls.load() == 1);
        CHECK(g_curl_slist_append_calls.load() == fail_call);
        CHECK(g_curl_slist_free_calls.load() == (fail_call == 2 ? 1 : 0));
        CHECK(g_curl_easy_cleanup_calls.load() == 1);
        CHECK(g_curl_multi_init_calls.load() == 0);
        CHECK(g_curl_multi_add_handle_calls.load() == 0);
        CHECK(g_curl_multi_perform_calls.load() == 0);
        check_transport_failure_persisted(state, "slist", before, after);
    }

    // 5. curl_easy_setopt failures abort before any transfer and clean up.
    const CURLoption bad_options[] = {
        CURLOPT_HTTPHEADER, CURLOPT_USERAGENT, CURLOPT_TIMEOUT_MS,
        CURLOPT_SSL_VERIFYPEER, CURLOPT_PROTOCOLS_STR, CURLOPT_CAINFO};
    for (CURLoption option : bad_options) {
        reset_curl_transport_test_state();
        write_transport_queue(state, endpoint);
        if (option == CURLOPT_CAINFO)
            setenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE", "/nonexistent/ca.pem", 1);
        else
            unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");
        g_fail_curl_setopt_option = static_cast<int>(option);
        before = static_cast<long long>(std::time(nullptr));
        flush_pending_reports(state);
        after = static_cast<long long>(std::time(nullptr));
        CHECK(g_fail_curl_setopt_option.load() == -1);
        CHECK(g_curl_easy_init_calls.load() == 1);
        CHECK(g_curl_slist_free_calls.load() == 1);
        CHECK(g_curl_easy_cleanup_calls.load() == 1);
        CHECK(g_curl_multi_init_calls.load() == 0);
        CHECK(g_curl_multi_add_handle_calls.load() == 0);
        CHECK(g_curl_multi_perform_calls.load() == 0);
        check_transport_failure_persisted(state, "setopt", before, after);
    }
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    // 6. curl_multi_poll error is a normal Retry with cleanup and writeback.
    reset_curl_transport_test_state();
    write_transport_queue(state, endpoint);
    g_force_curl_multi_perform_running = true;
    g_fail_curl_multi_poll = true;
    before = static_cast<long long>(std::time(nullptr));
    flush_pending_reports(state);
    after = static_cast<long long>(std::time(nullptr));
    CHECK(g_curl_slist_free_calls.load() == 1);
    CHECK(g_curl_easy_cleanup_calls.load() == 1);
    CHECK(g_curl_multi_init_calls.load() == 1);
    CHECK(g_curl_multi_cleanup_calls.load() == 1);
    CHECK(g_curl_multi_add_handle_calls.load() == 1);
    CHECK(g_curl_multi_perform_calls.load() >= 1);
    CHECK(g_curl_multi_poll_calls.load() >= 1);
    check_transport_failure_persisted(state, "poll", before, after);

    CHECK(fcntl(listener, F_SETFL, O_NONBLOCK) == 0);
    const int unexpected = accept(listener, nullptr, nullptr);
    if (unexpected >= 0) close(unexpected);
    CHECK(unexpected < 0);
    close(listener);

    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

void async_nonblocking_case()
{
    using appstore::install_report::record_successful_install;
    using appstore::install_report::request_async_flush;
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int reuse = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in address {};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    CHECK(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0);
    CHECK(listen(listener, 8) == 0);
    socklen_t length = sizeof(address);
    CHECK(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0);
    const int port = ntohs(address.sin_port);

    char temp[] = "/tmp/appstore-install-report-async.XXXXXX";
    char *created = mkdtemp(temp);
    CHECK(created != nullptr);
    const fs::path root = created;
    const fs::path state = root / "state";
    const fs::path serial_file = root / "fake-serial";
    write_file(serial_file, "00001234abcdef01");
    const std::string endpoint =
        "https://localhost:" + std::to_string(port) + "/v1/installations";
    setenv("M5APPSTORE_INSTALL_REPORT_URL", endpoint.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", serial_file.c_str(), 1);
    setenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT", "1", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_CA_BUNDLE");

    record_successful_install(state, "slow-package", record_uuid("slow-package"));
    CHECK(record_files(state).size() == 1);
    const auto started = std::chrono::steady_clock::now();
    request_async_flush(state);
    const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    CHECK(call_ms < 250);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    bool attempted = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto files = record_files(state);
        if (files.size() == 1) {
            const json entry = read_record_entry(files[0]);
            if (entry["attempts"].get<int>() >= 1) {
                attempted = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(attempted);
    const auto files = record_files(state);
    CHECK(files.size() == 1);
    const json entry = read_record_entry(files[0]);
    CHECK(entry["package"] == "slow-package");
    const auto stop_started = std::chrono::steady_clock::now();
    appstore::install_report::shutdown_async_flush();
    const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - stop_started)
                             .count();
    CHECK(stop_ms < 500);
    close(listener);
    setenv("M5APPSTORE_INSTALL_REPORT_URL", "", 1);
    unsetenv("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE");
    unsetenv("M5APPSTORE_INSTALL_REPORT_TIMEOUT");
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

#endif

}  // namespace

int main()
{
    package_name_cases();
    report_url_cases();
    serial_cases();
    hash_and_payload_cases();
    status_cases();
    retry_after_cases();
    backoff_cases();
    queue_cases();
    lock_conflict_and_quarantine_cases();
    timer_tick_cases();
    storage_merge_and_directory_cases();
    uuid_storage_and_occupancy_cases();
#ifdef APPSTORE_USE_LIBCURL
    curl_transport_failure_case();
    async_nonblocking_case();
#endif
    std::cout << "install report unit tests passed: " << checks << " checks\n";
    return 0;
}
