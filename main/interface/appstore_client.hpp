/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

// UI-facing data contracts and typed client operations for the AppStore bridge.

#include "appstore_protocol.hpp"
#include "appstore_text.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace appstore {

struct StoreApp {
    std::string id;
    std::string share_code;
    std::string name;
    std::string version;
    std::string installed_version;
    std::string category;
    std::vector<std::string> categories;
    bool installed = false;
    bool recommended = false;
    std::string size;
    std::string description;
    std::string author;
    std::string git_url;
    std::string images;
    std::string dependencies;
    std::string registry_name;
    std::string updated_at;
    std::string review_status;
    bool installable = false;
    std::string package;
    int screenshot_count = -1;
    // Bit set from the registry permissions object. Zero when the registry
    // does not declare permissions, so older summaries stay readable.
    uint32_t permissions = 0;
    std::string published_at;
    // Older registries do not report a count. Zero is a valid reported value.
    int64_t install_count = -1;
};

// Order matches the app detail permission icon row.
enum AppPermission : uint32_t {
    kPermissionNetwork = 1u << 0,
    kPermissionMicrophone = 1u << 1,
    kPermissionCamera = 1u << 2,
    kPermissionImu = 1u << 3,
    kPermissionHardware = 1u << 4,
    kPermissionBackground = 1u << 5,
    kPermissionDisplay = 1u << 6,
};

struct RegistryEntry {
    std::string url;
    std::string name;
    std::string status;
    std::string count;
    std::string updated_at;
    std::string error;
    std::string region;
    bool enabled = true;
    bool builtin = false;
};

struct SummaryData {
    std::string repo_status;
    std::string free_space;
    std::string root_path;
    std::vector<std::string> categories;
    std::vector<StoreApp> apps;
    std::string warning;
    bool saw_meta = false;
    bool package_running = false;
    bool package_status_only = false;
    bool package_status_valid = false;
};

struct RegionData {
    std::string code = "auto";
    std::string label = "Auto";
    std::string registry_url;
    std::string active = "default";
};

struct RegistryData {
    RegionData region;
    std::vector<RegistryEntry> entries;
    std::vector<std::string> lines;
};

struct RegistryConfig {
    std::string region = "auto";
    std::string active_region = "default";
    std::vector<RegistryEntry> entries;
};

struct SyncStatus {
    bool running = false;
    bool cancel_requested = false;
    std::string url;
    std::string detail;
    int percent = -1;
    std::string phase;
    std::string updated_at;
};

enum class SortRule {
    Updated,
    Published,
    Name,
    Installs,
};

std::string one_line(std::string value, size_t max_len);
std::string trim(std::string value);
int utf8_display_width(const std::string &text);
std::vector<std::string> wrap_display_text(std::string text, int max_width);

bool has_blocking_missing(const std::string &missing);
std::string missing_install_message(const std::string &missing);
bool can_install_app(const StoreApp &app);
bool can_reinstall_app(const StoreApp &app);
bool can_upgrade_app(const StoreApp &app);
std::string review_label(const StoreApp &app);

std::string job_action_label(const std::string &action);
std::string backend_error_message(const std::string &out);
std::string sync_status_message(const std::string &out);

std::string upper_ascii(std::string value);
std::string first_csv(std::string value);
std::vector<std::string> split_csv_paths(const std::string &value);
std::string sort_rule_label(SortRule rule);
void sort_apps(std::vector<StoreApp> &apps, SortRule rule);

void set_backend_executable_path(std::string path);
const std::string &backend_executable_path();
bool start_backend_service();
void stop_backend_service();
std::string backend_capture(const std::vector<std::string> &args, int *rc = nullptr);
SyncStatus load_sync_status();
bool cancel_sync();
bool cancel_package_prepare();
RegistryConfig load_registry_config();
bool replace_registry_config(const RegistryConfig &config);
bool clear_cached_catalog();
SummaryData load_summary(SortRule rule);
SummaryData load_package_status();
RegistryData load_registries(const std::string &fallback_registry_url);

}  // namespace appstore
