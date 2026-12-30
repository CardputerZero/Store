/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "appstore_client.hpp"

// Backend protocol parsing and catalog/package business rules.
#include "appstore_backend_bridge.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

#include "cp0_lvgl_app.h"

namespace appstore {

namespace {

std::string g_backend_executable_path = "M5CardputerZero-AppStore";

std::string preview_output(const std::string &output)
{
    std::string preview = one_line(output, 180);
    return preview.empty() ? "-" : preview;
}

std::string json_escape_cpp(const std::string &value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(ch));
                    out += buf;
                } else {
                    out += ch;
                }
                break;
        }
    }
    return out;
}

std::string registry_config_json(const RegistryConfig &config)
{
    std::string out = "{\"region\":\"" + json_escape_cpp(config.region) +
        "\",\"active_region\":\"" + json_escape_cpp(config.active_region) +
        "\",\"registries\":[";
    for (size_t i = 0; i < config.entries.size(); ++i) {
        const RegistryEntry &entry = config.entries[i];
        if (i) out += ',';
        out += "{\"name\":\"" + json_escape_cpp(entry.name) +
            "\",\"url\":\"" + json_escape_cpp(entry.url) +
            "\",\"enabled\":" + std::string(entry.enabled ? "true" : "false") +
            ",\"builtin\":" + std::string(entry.builtin ? "true" : "false") +
            ",\"region\":\"" + json_escape_cpp(entry.region) + "\"}";
    }
    out += "]}";
    return out;
}

}  // namespace

std::string one_line(std::string value, size_t max_len)
{
    for (char &ch : value) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    if (value.size() > max_len) {
        size_t keep = max_len > 3 ? max_len - 3 : max_len;
        while (keep > 0 && keep < value.size() &&
               (static_cast<unsigned char>(value[keep]) & 0xC0) == 0x80) {
            --keep;
        }
        value.resize(keep);
        value += "...";
    }
    return value;
}

std::string trim(std::string value)
{
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
    return value;
}

namespace {

size_t utf8_char_len(unsigned char ch)
{
    if ((ch & 0x80) == 0) return 1;
    if ((ch & 0xE0) == 0xC0) return 2;
    if ((ch & 0xF0) == 0xE0) return 3;
    if ((ch & 0xF8) == 0xF0) return 4;
    return 1;
}

struct DebianVersion {
    std::string epoch;
    std::string upstream;
    std::string revision;
};

bool ascii_digit(unsigned char ch)
{
    return ch >= '0' && ch <= '9';
}

bool ascii_alpha(unsigned char ch)
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

bool ascii_alnum(unsigned char ch)
{
    return ascii_digit(ch) || ascii_alpha(ch);
}

std::string trim_debian_version(std::string value)
{
    size_t begin = 0;
    while (begin < value.size() && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
    size_t end = value.size();
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) --end;
    return value.substr(begin, end - begin);
}

bool valid_debian_version_chars(const std::string &value)
{
    for (unsigned char ch : value) {
        if (!ascii_alnum(ch) && ch != '.' && ch != '+' && ch != '-' && ch != '~' && ch != ':')
            return false;
    }
    return true;
}

bool valid_debian_epoch(const std::string &epoch)
{
    size_t start = 0;
    while (start < epoch.size() && epoch[start] == '0') ++start;
    const size_t digits = epoch.size() - start;
    if (digits != 10) return digits < 10;
    return epoch.compare(start, digits, "2147483647") <= 0;
}

bool parse_debian_version(const std::string &value, DebianVersion &out)
{
    std::string rest = trim_debian_version(value);
    if (rest.empty() || !valid_debian_version_chars(rest)) return false;
    const size_t colon = rest.find(':');
    if (colon != std::string::npos) {
        out.epoch = rest.substr(0, colon);
        if (!out.epoch.empty() && out.epoch.front() == '+') out.epoch.erase(out.epoch.begin());
        if (out.epoch.empty()) return false;
        for (unsigned char ch : out.epoch) {
            if (!ascii_digit(ch)) return false;
        }
        if (!valid_debian_epoch(out.epoch)) return false;
        rest = rest.substr(colon + 1);
    } else {
        out.epoch = "0";
    }
    if (rest.empty()) return false;
    const size_t dash = rest.rfind('-');
    if (dash != std::string::npos) {
        out.upstream = rest.substr(0, dash);
        out.revision = rest.substr(dash + 1);
        if (out.upstream.empty() || out.revision.empty() ||
            out.revision.find(':') != std::string::npos) return false;
    } else {
        out.upstream = rest;
        out.revision.clear();
    }
    return ascii_digit(static_cast<unsigned char>(out.upstream.front()));
}

int compare_decimal_strings(std::string left, std::string right)
{
    size_t left_start = 0;
    while (left_start < left.size() && left[left_start] == '0') ++left_start;
    size_t right_start = 0;
    while (right_start < right.size() && right[right_start] == '0') ++right_start;
    const size_t left_size = left.size() - left_start;
    const size_t right_size = right.size() - right_start;
    if (left_size != right_size) return left_size < right_size ? -1 : 1;
    for (size_t index = 0; index < left_size; ++index) {
        const char left_ch = left[left_start + index];
        const char right_ch = right[right_start + index];
        if (left_ch != right_ch) return left_ch < right_ch ? -1 : 1;
    }
    return 0;
}

int debian_char_order(unsigned char ch)
{
    if (ch == 0 || ascii_digit(ch)) return 0;
    if (ch == '~') return -1;
    if (ascii_alpha(ch)) return static_cast<int>(ch);
    return static_cast<int>(ch) + 256;
}

int compare_debian_part(const std::string &left, const std::string &right)
{
    size_t left_index = 0;
    size_t right_index = 0;
    while (left_index < left.size() || right_index < right.size()) {
        int first_digit_diff = 0;
        while ((left_index < left.size() &&
                !ascii_digit(static_cast<unsigned char>(left[left_index]))) ||
               (right_index < right.size() &&
                !ascii_digit(static_cast<unsigned char>(right[right_index])))) {
            const unsigned char left_ch =
                left_index < left.size() ? static_cast<unsigned char>(left[left_index]) : 0;
            const unsigned char right_ch =
                right_index < right.size() ? static_cast<unsigned char>(right[right_index]) : 0;
            const int left_order = debian_char_order(left_ch);
            const int right_order = debian_char_order(right_ch);
            if (left_order != right_order) return left_order < right_order ? -1 : 1;
            if (left_index < left.size()) ++left_index;
            if (right_index < right.size()) ++right_index;
        }
        while (left_index < left.size() && left[left_index] == '0') ++left_index;
        while (right_index < right.size() && right[right_index] == '0') ++right_index;
        while (left_index < left.size() && right_index < right.size() &&
               ascii_digit(static_cast<unsigned char>(left[left_index])) &&
               ascii_digit(static_cast<unsigned char>(right[right_index]))) {
            if (first_digit_diff == 0)
                first_digit_diff = static_cast<unsigned char>(left[left_index]) -
                                   static_cast<unsigned char>(right[right_index]);
            ++left_index;
            ++right_index;
        }
        if (left_index < left.size() &&
            ascii_digit(static_cast<unsigned char>(left[left_index]))) return 1;
        if (right_index < right.size() &&
            ascii_digit(static_cast<unsigned char>(right[right_index]))) return -1;
        if (first_digit_diff != 0) return first_digit_diff < 0 ? -1 : 1;
    }
    return 0;
}

int compare_debian_versions(const std::string &left, const std::string &right)
{
    DebianVersion left_version;
    DebianVersion right_version;
    if (!parse_debian_version(left, left_version) ||
        !parse_debian_version(right, right_version)) return 0;
    const int epoch_order = compare_decimal_strings(left_version.epoch, right_version.epoch);
    if (epoch_order != 0) return epoch_order;
    const int upstream_order = compare_debian_part(left_version.upstream, right_version.upstream);
    if (upstream_order != 0) return upstream_order;
    return compare_debian_part(left_version.revision, right_version.revision);
}

std::string app_sort_name(const StoreApp &app)
{
    return match_key(app.name);
}

bool app_title_less(const StoreApp &a, const StoreApp &b)
{
    std::string an = app_sort_name(a);
    std::string bn = app_sort_name(b);
    if (an != bn) return an < bn;
    return a.id < b.id;
}

}  // namespace

int utf8_display_width(const std::string &text)
{
    int width = 0;
    for (size_t i = 0; i < text.size();) {
        unsigned char ch = static_cast<unsigned char>(text[i]);
        size_t len = utf8_char_len(ch);
        if (i + len > text.size()) len = 1;
        width += ch < 0x80 ? 1 : 2;
        i += len;
    }
    return width;
}

std::vector<std::string> wrap_display_text(std::string text, int max_width)
{
    for (char &ch : text) {
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    text = trim(text);
    std::vector<std::string> lines;
    std::string current;
    int current_width = 0;
    size_t last_space_pos = std::string::npos;
    int width_at_last_space = 0;

    for (size_t i = 0; i < text.size();) {
        unsigned char ch = static_cast<unsigned char>(text[i]);
        size_t len = utf8_char_len(ch);
        if (i + len > text.size()) len = 1;
        std::string token = text.substr(i, len);
        int token_width = ch < 0x80 ? 1 : 2;
        bool is_space = ch < 0x80 && std::isspace(ch);
        if (is_space && current.empty()) {
            i += len;
            continue;
        }
        current += token;
        current_width += token_width;
        if (is_space) {
            last_space_pos = current.size() - token.size();
            width_at_last_space = current_width - token_width;
        }
        if (current_width > max_width) {
            if (last_space_pos != std::string::npos && width_at_last_space > 0) {
                lines.push_back(trim(current.substr(0, last_space_pos)));
                current = trim(current.substr(last_space_pos + 1));
                current_width = utf8_display_width(current);
            } else {
                std::string overflow = token;
                current.resize(current.size() - token.size());
                if (!current.empty()) lines.push_back(trim(current));
                current = overflow;
                current_width = token_width;
            }
            last_space_pos = std::string::npos;
            width_at_last_space = 0;
        }
        i += len;
    }
    current = trim(current);
    if (!current.empty()) lines.push_back(current);
    if (lines.empty()) lines.push_back("-");
    return lines;
}

bool has_blocking_missing(const std::string &missing)
{
    std::istringstream stream(missing);
    std::string token;
    while (std::getline(stream, token, ',')) {
        if (!token.empty() && token != "root-write") return true;
    }
    return false;
}

std::string missing_install_message(const std::string &missing)
{
    if (missing.find("review-approved") != std::string::npos) return "Only approved apps can install";
    if (missing.find("deb-only") != std::string::npos) return "Only .deb packages are supported";
    if (missing.find("md5") != std::string::npos) return "Registry MD5 is required";
    if (missing.find("package-name") != std::string::npos) return "Deb package name is required";
    if (missing.find("package") != std::string::npos) return "Download URL is required";
    return "Install metadata is incomplete";
}

bool can_install_app(const StoreApp &app)
{
    return app.installable && app.review_status == "approved";
}

bool can_reinstall_app(const StoreApp &app)
{
    return app.installed && can_install_app(app);
}

bool can_upgrade_app(const StoreApp &app)
{
    return app.installed && can_install_app(app) &&
           compare_debian_versions(app.version, app.installed_version) > 0;
}

std::string review_label(const StoreApp &app)
{
    return app.review_status.empty() ? "not approved" : app.review_status;
}

std::string job_action_label(const std::string &action)
{
    if (action == "uninstall") return "Deleting";
    if (action == "upgrade") return "Upgrading";
    if (action == "reinstall") return "Reinstalling";
    return "Installing";
}

std::string backend_error_message(const std::string &out)
{
    std::string fallback;
    std::string error;
    std::istringstream stream(out);
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.empty() || fields[0] == "PROGRESS") continue;
        if (fields[0] == "ERROR") {
            error = fields.size() >= 2 && !fields[1].empty() ? fields[1] : "Operation failed";
            if (fields.size() >= 3 && !fields[2].empty())
                error += " (code " + fields[2] + ")";
            continue;
        }
        if (!trim(line).empty()) fallback = line;
    }
    if (!error.empty()) return error;
    if (!fallback.empty()) return fallback;
    return out.empty() ? "Operation failed" : out;
}

std::string sync_status_message(const std::string &out)
{
    std::string error;
    std::istringstream stream(out);
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.empty()) continue;
        if (fields[0] == "ERROR" && fields.size() >= 2 && !fields[1].empty()) {
            error = fields[1];
        } else if (fields[0] == "SYNC" && fields.size() >= 6) {
            if (fields[5] == "Catalog synced") return "";
            if (!fields[5].empty()) return fields[5];
        }
    }
    return error;
}

std::string upper_ascii(std::string value)
{
    for (char &ch : value) {
        if (ch >= 'a' && ch <= 'z') {
            ch = static_cast<char>(ch - 'a' + 'A');
        }
    }
    return value;
}

std::string first_csv(std::string value)
{
    size_t comma = value.find(',');
    if (comma != std::string::npos) value.resize(comma);
    return trim(value);
}

std::vector<std::string> split_csv_paths(const std::string &value)
{
    std::vector<std::string> out;
    std::string cur;
    for (char ch : value) {
        if (ch == ',') {
            cur = trim(cur);
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    cur = trim(cur);
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string sort_rule_label(SortRule rule)
{
    switch (rule) {
        case SortRule::Updated: return "Updated";
        case SortRule::Published: return "Published";
        case SortRule::Name: return "Name";
        case SortRule::Installs: return "Installs";
    }
    return "Updated";
}

void sort_apps(std::vector<StoreApp> &apps, SortRule rule)
{
    std::stable_sort(apps.begin(), apps.end(), [rule](const StoreApp &a, const StoreApp &b) {
        // The registry emits both timestamps in the same ISO 8601 UTC format.
        // Empty dates and unknown counts (-1) naturally follow reported values.
        switch (rule) {
            case SortRule::Updated:
                if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
                break;
            case SortRule::Published:
                if (a.published_at != b.published_at) return a.published_at > b.published_at;
                break;
            case SortRule::Installs:
                if (a.install_count != b.install_count) return a.install_count > b.install_count;
                break;
            case SortRule::Name:
                break;
        }
        return app_title_less(a, b);
    });
}

void set_backend_executable_path(std::string path)
{
    g_backend_executable_path = std::move(path);
}

const std::string &backend_executable_path()
{
    return g_backend_executable_path;
}

bool start_backend_service()
{
    return true;
}

void stop_backend_service()
{
}

std::string backend_capture(const std::vector<std::string> &args, int *rc)
{
    init_appstore_backend_bridge();
    int result = 1;
    std::string output = "ERROR\tStore backend bridge unavailable\n";
    appstore_signal_backend_api(
        std::list<std::string>(args.begin(), args.end()),
        [&](int code, std::string data) {
            result = code;
            output = std::move(data);
        });
    if (rc) *rc = result;
    return output;
}

SyncStatus load_sync_status()
{
    SyncStatus status;
    std::istringstream stream(backend_capture({"--sync-status"}));
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.size() >= 8 && fields[0] == "STATUS") {
            status.running = fields[1] != "0";
            status.cancel_requested = fields[2] != "0";
            status.url = fields[3];
            status.detail = fields[4];
            status.percent = std::atoi(fields[5].c_str());
            status.phase = fields[6];
            status.updated_at = fields[7];
            break;
        }
    }
    return status;
}

bool cancel_sync()
{
    init_appstore_backend_bridge();
    bool result = false;
    appstore_signal_sync_cancel([&](bool accepted) { result = accepted; });
    return result;
}

bool cancel_package_prepare()
{
    init_appstore_backend_bridge();
    bool result = false;
    appstore_signal_package_cancel([&](bool accepted) { result = accepted; });
    return result;
}

RegistryConfig load_registry_config()
{
    RegistryConfig config;
    int rc = -1;
    std::string output = backend_capture({"--registry-config"}, &rc);
    if (rc != 0) {
        std::fprintf(stderr, "[Store UI] registry config load failed rc=%d preview=%s\n",
                     rc, preview_output(output).c_str());
        return config;
    }
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.empty()) continue;
        if (fields[0] == "CONFIG" && fields.size() >= 4) {
            config.region = fields[1];
            config.active_region = fields[2];
        } else if (fields[0] == "CONFIG_REG" && fields.size() >= 7) {
            RegistryEntry entry;
            entry.name = fields[2];
            entry.url = fields[3];
            entry.enabled = fields[4] != "0";
            entry.builtin = fields[5] == "1";
            entry.region = fields[6];
            config.entries.push_back(entry);
        }
    }
    return config;
}

bool replace_registry_config(const RegistryConfig &config)
{
    int rc = -1;
    std::string payload = registry_config_json(config);
    std::string output = backend_capture({"--replace-registry-config", payload}, &rc);
    bool ok = rc == 0 && output.find("ERROR") == std::string::npos;
    std::fprintf(stderr, "[Store UI] registry config replace rc=%d ok=%d preview=%s\n",
                 rc, ok ? 1 : 0, preview_output(output).c_str());
    return ok;
}

bool clear_cached_catalog()
{
    int rc = -1;
    const std::string output = backend_capture({"--clear-registry-cache"}, &rc);
    if (rc != 0)
        std::fprintf(stderr, "[Store UI] registry cache clear failed rc=%d preview=%s\n",
                     rc, preview_output(output).c_str());
    return rc == 0;
}

SummaryData load_package_status()
{
    SummaryData data;
    data.package_status_only = true;
    int rc = -1;
    const std::string output = backend_capture({"--package-status"}, &rc);
    if (rc != 0) {
        std::fprintf(stderr, "[Store UI] package status failed rc=%d bytes=%zu preview=%s\n",
                     rc, output.size(), preview_output(output).c_str());
        return data;
    }
    const ParsedPackageStatus status = parse_package_status(output);
    data.package_running = status.running;
    data.package_status_valid = status.valid;
    return data;
}

SummaryData load_summary(SortRule rule)
{
    SummaryData data;
    int rc = -1;
    std::string output = backend_capture({"--summary"}, &rc);
    if (rc != 0) {
        data.warning = "Unable to load cache: " + one_line(backend_error_message(output), 80);
        std::fprintf(stderr, "[Store UI] summary failed rc=%d bytes=%zu warning=%s preview=%s\n",
                     rc, output.size(), data.warning.c_str(), preview_output(output).c_str());
        return data;
    }
    if (trim(output).empty()) {
        data.warning = "Unable to load cache: native backend returned no data";
        std::fprintf(stderr, "[Store UI] summary empty rc=%d bytes=%zu warning=%s\n",
                     rc, output.size(), data.warning.c_str());
        return data;
    }
    std::istringstream stream(output);
    std::string line;
    int meta_count = 0;
    int category_count = 0;
    int warning_count = 0;
    int app_count = 0;
    int ignored_count = 0;

    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.empty()) continue;
        if (fields[0] == "META" && fields.size() >= 5) {
            ++meta_count;
            data.saw_meta = true;
            data.repo_status = fields[2];
            data.free_space = fields[3];
            data.root_path = fields[4];
        } else if (fields[0] == "CAT" && fields.size() >= 2) {
            ++category_count;
            data.categories.push_back(fields[1]);
        } else if (fields[0] == "WARN" && fields.size() >= 2) {
            ++warning_count;
            data.warning = fields[1];
        } else if (fields[0] == "PACKAGE_RUNNING" && fields.size() >= 3) {
            data.package_running = true;
        } else if (fields[0] == "APP" && fields.size() >= 13) {
            ++app_count;
            StoreApp app;
            app.id = fields[1];
            app.name = fields[2];
            app.version = fields[3];
            app.category = fields[4];
            app.installed = fields[5] == "1";
            app.recommended = fields[6] == "1";
            app.size = fields[7];
            app.description = fields[8];
            app.author = fields[9];
            app.git_url = fields[10];
            app.images = fields[11];
            app.dependencies = fields[12];
            if (fields.size() >= 14) app.share_code = fields[13];
            if (fields.size() >= 15) app.registry_name = fields[14];
            if (fields.size() >= 16) app.updated_at = fields[15];
            if (fields.size() >= 17) app.review_status = fields[16];
            if (fields.size() >= 18) app.installable = fields[17] == "1";
            if (fields.size() >= 19) app.installed_version = fields[18];
            if (fields.size() >= 21) app.package = fields[20];
            if (fields.size() >= 22) app.screenshot_count = std::atoi(fields[21].c_str());
            if (fields.size() >= 23) app.permissions = static_cast<uint32_t>(std::strtoul(fields[22].c_str(), nullptr, 10));
            if (fields.size() >= 24) app.published_at = fields[23];
            if (app.updated_at.empty()) app.updated_at = app.published_at;
            if (fields.size() >= 25) {
                const auto &value = fields[24];
                const char *end = value.data() + value.size();
                int64_t count = 0;
                const auto parsed = std::from_chars(value.data(), end, count);
                if (parsed.ec == std::errc{} && parsed.ptr == end && count >= 0)
                    app.install_count = count;
            }
            if (fields.size() >= 20) {
                std::istringstream categories(fields[19]);
                std::string category;
                while (std::getline(categories, category, '\x1f'))
                    if (!category.empty()) app.categories.push_back(category);
            }
            if (app.categories.empty() && !app.category.empty())
                app.categories.push_back(app.category);
            data.apps.push_back(app);
        } else if (!trim(line).empty()) {
            ++ignored_count;
            std::fprintf(stderr, "[Store UI] summary ignored line fields=%zu text=%s\n",
                         fields.size(), one_line(line, 160).c_str());
        }
    }

    if (!data.apps.empty()) sort_apps(data.apps, rule);
    std::fprintf(stderr,
                 "[Store UI] summary parsed rc=%d bytes=%zu meta=%d cats=%d warn=%d apps=%d ignored=%d saw_meta=%d status=%s\n",
                 rc, output.size(), meta_count, category_count, warning_count, app_count, ignored_count,
                 data.saw_meta ? 1 : 0, data.repo_status.c_str());
    return data;
}

RegistryData load_registries(const std::string &fallback_registry_url)
{
    RegistryData data;
    data.region.registry_url = fallback_registry_url;

    std::string regions_output = backend_capture({"--regions"});
    std::istringstream regions_stream(regions_output);
    std::string region_line;
    while (std::getline(regions_stream, region_line)) {
        auto fields = split_tab(region_line);
        if (fields.size() >= 4 && fields[0] == "REGION") {
            data.region.code = fields[1];
            data.region.label = fields[2];
            data.region.registry_url = fields[3];
            if (fields.size() >= 5) data.region.active = fields[4];
            break;
        }
    }

    std::string output = backend_capture({"--registries"});
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        auto fields = split_tab(line);
        if (fields.size() >= 5 && fields[0] == "REG") {
            RegistryEntry entry;
            entry.url = fields[1];
            entry.status = fields[2];
            entry.count = fields[3];
            entry.updated_at = fields[4];
            if (fields.size() >= 6) entry.error = fields[5];
            if (fields.size() >= 7) entry.enabled = fields[6] != "0";
            entry.name = fields.size() >= 8 && !fields[7].empty() ? fields[7] : entry.url;
            if (fields.size() >= 9) entry.builtin = fields[8] == "1";
            if (fields.size() >= 10) entry.region = fields[9];
            std::string item = std::string(entry.enabled ? "on  " : "off ") + entry.status + "  " + entry.count + " apps";
            if (!entry.updated_at.empty()) item += "  " + entry.updated_at.substr(5, 5);
            if (!entry.error.empty()) {
                item += "  " + one_line(entry.error, 30);
            } else {
                item += "  " + entry.url;
            }
            data.entries.push_back(entry);
            data.lines.push_back(item);
        }
    }
    if (data.lines.empty()) {
        data.lines.push_back("not synced  0 apps  " + data.region.registry_url);
    }
    return data;
}

}  // namespace appstore
