/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

// Device-side successful-install reporting.
//
// Reporting is disabled unless an explicit HTTPS endpoint is configured.  The
// persistent queue stores each pending event as an object with fields `id`,
// `device_hash`, `package`, `endpoint`, `attempts` and `next_attempt_at`; the
// raw device serial number is never persisted, logged, passed on a command line
// or sent.

#include <cstddef>
#include <filesystem>
#include <string>

namespace appstore {
namespace install_report {

enum class DeliveryOutcome {
    Delivered,
    Retry,
    Permanent,
};

// Debian package name: at least two characters, starts with [a-z0-9], then
// only [a-z0-9+-.] (no upper case letters).
bool valid_debian_package_name(const std::string &package);

// Accepts an explicit HTTPS origin (https://host[:port]) or an explicit
// https://host[:port]/v1/installations endpoint.  Returns the full endpoint URL.
bool normalize_report_url(const std::string &raw, std::string &endpoint);

// Trims surrounding whitespace/NUL, lowercases, preserves leading zeros and
// accepts exactly 16 hexadecimal characters that are not all zero.
bool parse_serial_text(const std::string &raw, std::string &normalized);

// Extracts the Serial line from /proc/cpuinfo text.
bool parse_cpuinfo_serial(const std::string &cpuinfo, std::string &normalized);

// Reads /proc/device-tree/serial-number, falling back to /proc/cpuinfo Serial.
// M5APPSTORE_INSTALL_REPORT_SERIAL_FILE supplies a test-only file override and
// suppresses /proc reads entirely.
bool read_device_serial(std::string &normalized);

std::string sha256_hex(const std::string &value);

// Builds the exact UTF-8 JSON body: only schema_version (number 1),
// device_hash (64 lower-case hex) and package.
bool build_install_payload(const std::string &device_hash, const std::string &package,
                           std::string &payload);

DeliveryOutcome classify_http_status(long status);

// Best-effort: records one successful install/reinstall/upgrade in the
// persistent queue when reporting is configured and a valid device serial is
// available.  Never throws and never performs network I/O.
void record_successful_install(const std::filesystem::path &state_dir, const std::string &package);

// Best-effort CLI/short-lived process flush: sends due queued reports for the
// configured endpoint within a bounded batch and total time budget.  Must be
// called outside the package transaction lock.  Never throws.
void flush_pending_reports(const std::filesystem::path &state_dir);

// UI/background trigger: schedules a bounded flush on a process-lifetime
// background worker without blocking the caller.  The worker automatically
// waits for the earliest retry deadline, continues unfinished batches with a
// short yield, sleeps when there is no matching pending entry, and can be
// stopped promptly with shutdown_async_flush().  Never throws.
void request_async_flush(const std::filesystem::path &state_dir);

// Stops the UI background worker, cancelling any in-flight HTTP request
// promptly and leaving unfinished queue entries untouched.  Safe to call
// multiple times and safe to call when no worker was started.  Never throws.
void shutdown_async_flush();

}  // namespace install_report
}  // namespace appstore
