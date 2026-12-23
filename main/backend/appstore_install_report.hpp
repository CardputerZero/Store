/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

// Device-side successful-install reporting (installation report v1).
//
// Without environment overrides, successful installs are reported to
// https://stats.cardputer.cc/v1/installations with the fixed User-Agent
// CardputerZero-Store/1.0.  M5APPSTORE_INSTALL_REPORT_URL keeps isolated
// HTTPS test endpoints working; an explicitly empty or invalid override
// disables reporting without falling back to the production endpoint.  Each
// pending event is stored as its own file in install-reports.d/<app-uuid>.json
// (mode 0600, atomic write, exactly one event per file) with fields `id`,
// `uuid`, `device_hash`, `package`, `endpoint`, `attempts`, `next_attempt_at`
// and (for entries created by this v1 implementation) `hash_version`; the raw
// device serial number is never persisted, logged, passed on a command line or
// sent. New `id` values are the canonical lowercase application UUID taken from
// the settled transaction's `app_snapshot.uuid`; legacy entries created before
// the UUID contract have no `uuid` field and keep their historical id. The
// UUID is local queue identity only: every HTTP body contains only
// schema_version, device_hash and package.
//
// On a standard UID-1000 installation the parent packages a user appstore.timer
// / appstore.service pair; appstore.service runs this executable with
// --install-report-tick (no arguments).  After a verified successful install
// the event is persisted first and systemd is notified non-blockingly.  The
// tick sends all due events, rescans for records that arrive while it is
// running, writes each result back immediately and stops the timer only when no
// matching retryable event remains.  Refresh/backfill triggers only notify the
// timer when matching pending work (including recoverable legacy/staged queues)
// exists: due work uses restart, while a future-deadline-only refresh uses
// start so an active timer's schedule is not reset.  Custom state/endpoint
// setups (including tests) never touch the real user systemd: they keep the
// existing UI background-worker / CLI one-shot fallback behavior.  All senders
// share install-reports.flush.lock.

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

enum class RecordOutcome {
    Skipped,
    Enqueued,
    Staged,
};

// Production installation report endpoint used when the URL override is unset.
constexpr const char *kProductionEndpoint =
    "https://stats.cardputer.cc/v1/installations";
// Fixed User-Agent required by the report endpoint (Cloudflare checks it).
constexpr const char *kReportUserAgent = "CardputerZero-Store/1.0";
// Local queue marker for hashes produced with the formal v1 algorithm.
constexpr int kDeviceHashVersion = 1;

// Debian package name: at least two characters, starts with [a-z0-9], then
// only [a-z0-9+-.] (no upper case letters).
bool valid_debian_package_name(const std::string &package);

// Resolves the configured report endpoint from M5APPSTORE_INSTALL_REPORT_URL:
// unset selects kProductionEndpoint; an explicit empty string or an invalid
// value disables reporting and never falls back to production.
bool resolve_configured_endpoint(std::string &endpoint);

// Accepts an explicit HTTPS origin (https://host[:port]) or an explicit
// https://host[:port]/v1/installations endpoint.  Returns the full endpoint URL.
bool normalize_report_url(const std::string &raw, std::string &endpoint);

// True when endpoint resolves to the production host and installations path.
bool is_production_endpoint(const std::string &endpoint);

// Local queue compatibility: legacy entries (created before the formal v1
// hash existed, hash_version != 1) must never be sent to the production
// endpoint.  Non-production endpoints keep accepting legacy test entries.
bool queue_entry_sendable(const std::string &endpoint, int hash_version);

// Trims surrounding whitespace and trailing NUL/CR/LF, lowercases, preserves
// leading zeros and accepts exactly 16 hexadecimal characters that are not all
// zero, all identical or obvious placeholders.  A leading or internal NUL is
// rejected.
bool parse_serial_text(const std::string &raw, std::string &normalized);

// Extracts the Serial line from /proc/cpuinfo text.
bool parse_cpuinfo_serial(const std::string &cpuinfo, std::string &normalized);

// Reads /proc/device-tree/serial-number, falling back to /proc/cpuinfo Serial.
// M5APPSTORE_INSTALL_REPORT_SERIAL_FILE supplies a test-only file override and
// suppresses /proc reads entirely; it is refused when the production endpoint
// is active.
bool read_device_serial(std::string &normalized);

std::string sha256_hex(const std::string &value);

// Formal v1 algorithm: hex_lower(SHA256(UTF8("cardputerzero-store:device:v1:"
// + normalized_serial))).  No salt, newline, NUL or extra whitespace.
std::string device_hash_from_serial(const std::string &normalized_serial);

// Validates a standard 8-4-4-4-12 hexadecimal application UUID and normalizes
// accepted uppercase letters to lowercase. Rejects empty/malformed values,
// path separators, embedded NULs, the nil UUID and all-identical placeholders.
bool normalize_app_uuid(const std::string &raw, std::string &normalized);

// True when `uuid` is already a canonical lowercase valid application UUID.
bool valid_app_uuid(const std::string &uuid);

// Builds the exact UTF-8 JSON body: only schema_version (number 1),
// device_hash (64 lower-case hex) and package.  `app_uuid` is still validated
// as a canonical lowercase 8-4-4-4-12 UUID (uppercase input normalized) for
// local queue identity, but is not included in the HTTP body.
bool build_install_payload(const std::string &device_hash, const std::string &package,
                           const std::string &app_uuid, std::string &payload);

DeliveryOutcome classify_http_status(long status);

// Parses one Retry-After value: non-negative integer seconds or a standard
// HTTP date.  `now_epoch` is the reference time; zero seconds schedules at
// least one second in the future so a server response cannot create a hot
// loop.  Returns false for invalid, expired or overflowing values.
bool parse_retry_after_header(const std::string &value, long long now_epoch,
                              long long &deadline_epoch);

// Deterministic retry backoff helper, shared with the production delivery
// calculation.  The production schedule starts at 30s, 120s, 600s, keeps
// increasing and is capped at max_seconds (default 12h).  `jitter_unit` in
// [0, 1] adds positive 0..20% jitter; a negative value disables jitter for
// deterministic tests.
long long retry_backoff_delay_seconds(int attempts_after, int max_seconds,
                                      double jitter_unit);

// Best-effort: records one successful install/reinstall/upgrade as an
// independent file in install-reports.d/<app_uuid>.json.  `app_uuid` must be
// the validated `app_snapshot.uuid` from the settled transaction (never an
// inferred title/share-code/id fallback); an invalid or missing UUID skips the
// report with a redacted diagnostic and never affects the install result.
// Never throws and never performs network I/O or systemd notification.
void record_successful_install(const std::filesystem::path &state_dir, const std::string &package,
                               const std::string &app_uuid);

// Same as record_successful_install but reports whether the event was skipped,
// queued (including merging with an existing matching pending entry) or
// published independently while the queue lock stayed busy after the bounded
// ~200ms wait.
RecordOutcome record_successful_install_checked(const std::filesystem::path &state_dir,
                                                const std::string &package,
                                                const std::string &app_uuid);

// Emits a rate-limited local redacted diagnostic (stderr plus an append-only
// 0600 file in the state directory when it exists).  Never pass serials,
// complete hashes or response bodies here.
void note_report_skipped(const std::filesystem::path &state_dir, const std::string &reason);

// Best-effort CLI/short-lived process fallback flush: sends due queued reports
// for the configured endpoint within a bounded batch (at most four entries)
// and total time budget (six seconds).  Must be called outside the package
// transaction lock.  When the user-systemd timer owns delivery for the
// standard configuration, it only notifies the timer when matching pending
// work exists (no notification for an empty/unsendable queue) and returns
// without parallel sending.  Never throws.
void flush_pending_reports(const std::filesystem::path &state_dir);

// Short-lived CLI install fallback: after the event is persisted, spawn one
// detached one-shot helper process (`--flush-install-reports <state_dir>`) so
// the successful install returns without waiting for network I/O.  The helper
// performs one bounded flush pass and exits; stdio and extra descriptors are
// detached and the helper never inherits the package transaction lock.  When
// the user-systemd timer owns delivery, it is notified instead and no helper is
// spawned.
bool request_detached_flush(const std::filesystem::path &state_dir);

// UI/background fallback: schedules a bounded flush on a process-lifetime
// background worker without blocking the caller.  The worker automatically
// waits for the earliest retry deadline, continues unfinished batches with a
// short yield, sleeps when there is no matching pending entry, and can be
// stopped promptly with shutdown_async_flush().  When the user-systemd timer
// owns delivery, it is notified instead (only when matching pending/legacy
// work exists; due work restarts while a future-only refresh uses start) and
// no local worker is started.  Never throws.
void request_async_flush(const std::filesystem::path &state_dir);

// Stops the UI background worker, cancelling any in-flight HTTP request
// promptly and leaving unfinished queue entries untouched.  Safe to call
// multiple times and safe to call when no worker was started.  Never throws.
void shutdown_async_flush();

// Best-effort timer recovery after a tick stopped the user timer while a
// verified completed-install pending hand-off still needs a retry.  Issues
// `systemctl --user --no-block start appstore.timer` only when user-timer
// coordination is active for this state/endpoint (standard configuration or
// isolated test seam); no-op otherwise.  Never throws and performs no network
// I/O.
void start_install_report_timer(const std::filesystem::path &state_dir);

// Entry point for `M5CardputerZero-AppStore --install-report-tick` (oneshot
// appstore.service).  Migrates legacy queues if needed, processes every due
// event in install-reports.d/ in one pass (no four-entry or six-second batch
// limit), rescans for newly arrived due records until none remain, confirms
// each result locally immediately, never stops on a single failed item, and
// asks the user systemd timer to stop only when no matching retryable event
// remains.  Same-key duplicates are merged idempotently during the locked scan
// (preserving the primary id/valid backoff and isolating endpoints/hash
// versions); each record id is processed at most once per tick; corrupt
// records are moved to the rejected quarantine, permanent HTTP failures stay
// in the rejected quarantine, a single unreadable record is preserved with the
// timer active while other records proceed, and lock-busy / I/O /
// future-deadline states never stop the timer.  Custom
// state/endpoint test setups never invoke the real systemctl.  `allow_stop`
// only suppresses the final timer stop check (used when the tick entry found a
// persistent retryable hand-off that must keep the existing timer schedule);
// all queued due records are still processed normally.  Never throws; returns
// 0 on normal completion (2 for invalid invocation handled by caller).
int run_install_report_tick(const std::filesystem::path &state_dir,
                            bool allow_stop = true);

}  // namespace install_report
}  // namespace appstore
