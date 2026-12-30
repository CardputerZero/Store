# CardputerZero AppStore

Device-side APPLaunch application for browsing CardputerZero registries and installing apps from online registry metadata.

AppStore installs only Debian `.deb` packages whose registry review status is
`approved`. The backend downloads the `.deb` to the local cache first, verifies
the registry `download.md5`, then installs the local file with the Raspberry Pi
OS/Debian package tools. Installed apps can be launched through their APPLaunch
`.desktop` file and removed with the package manager.

## Runtime

The LVGL UI calls the native backend compiled into the AppStore executable for
registry, install, upgrade, and uninstall operations. No Python runtime or
backend service is required.

Useful backend environment variables:

```bash
M5APPSTORE_STATE_DIR=~/.local/share/cardputerzero-appstore
M5APPSTORE_APP_ROOT=/usr/share/APPLaunch
M5APPSTORE_ETC_DIR=/etc           # test-only override for the timezone files directory
M5APPSTORE_PACKAGE_TIMEOUT=3600   # seconds, 1..7200; slow dependency downloads
M5APPSTORE_INSTALL_REPORT_URL=    # explicit HTTPS test override; unset uses production, empty/invalid disables
M5APPSTORE_INSTALL_REPORT_CA_BUNDLE= # optional CA bundle path; TLS verification stays enabled
M5APPSTORE_INSTALL_REPORT_TIMEOUT=8  # seconds, 1..30; default request budget (also bounded by flush budget)
M5APPSTORE_INSTALL_REPORT_SERIAL_FILE= # test-only serial injection; refused for production endpoint
M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL= # test-only fake systemctl path; isolated non-production endpoint/state only
```

AppStore always runs `dpkg`/`apt` with the C locale (`LC_ALL=C`), even when the
system locale is translated (for example `zh_CN.UTF-8`), because package
diagnostics are parsed by the backend and its pending-transaction recovery.
Package management runs from the privileged helper and reports `PROGRESS`
records for apt dependency downloads (`dlstatus:`), dpkg state changes
(`pmstatus:`, `Unpacking`, `Setting up`) and a periodic heartbeat while it is
quiet, so the UI keeps waiting instead of reporting a failure.

While one package transaction still holds the lock, a second install reports
`PENDING_BUSY` with the running app/action/package. The UI then explains that
another operation is in progress instead of showing `INSTALLING FAILED`; the
request can be retried after the running helper exits. The helper execution
timeout in the UI stays above the backend package timeout so a slow download is
never killed by the UI's sudo layer.

On Linux with systemd running, the privileged package helper is launched through
`systemd-run --scope` in a transient system scope, outside the APPLaunch service
cgroup. The helper ignores SIGHUP, SIGPIPE, and SIGTERM forwarded by sudo while
the sudo parent exits, so closing the Store UI or a package postinst restarting
`APPLaunch.service` does not kill `dpkg`/`apt`; only a system shutdown/scope stop
signal from PID 1 or the cancel marker terminates it. The Store reconciles and
finalizes the pending transaction when it runs again. Explicit cancellation from
the progress screen once the privileged helper has started and a sudo timeout
write a sibling `package-cancel` marker containing the transaction id, which the
helper polls to stop the package-manager process group; Store exit, cancelled
sudo completions, and service restart do not write it. Exiting the Store after
the privileged helper has started leaves it active in the background; exiting
during preparation cancels the download. Short Back/Esc on the progress screen
cancels the active step (download preparation or the privileged helper). Hosts
without `systemd-run` fall back to the direct helper command; the scope path uses
`--expand-environment=no`, which requires systemd 254 or newer.

Default registry:

```text
https://cardputerzero.github.io/generated/registry.json
```

CN region registry:

```text
https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json
```

AppStore performs a fresh registry sync when it starts. Registry HTTP requests
send `Cache-Control: no-cache` and a timestamp query parameter so GitHub Pages
or intermediate CDN cache does not hide newly published entries. If a registry
cannot be loaded, the UI shows the load failure; if a previous catalog exists,
AppStore keeps showing the cached app list and marks the registry as cached.

Registry metadata and artwork are downloaded by a dedicated libcurl `curl_multi`
worker thread. Artwork is fetched in bounded batches of six requests so
synchronization remains responsive without exhausting device sockets. The worker
thread owns the only `CURLM` handle; callers from any thread submit a batch and
wait for its results. Cancelling a sync aborts in-flight transfers during both
connect and receive (the waiter calls `curl_multi_wakeup`, and the worker removes
the handles) within a few tens of milliseconds, deleting the partial `.tmp`
files. This replaced the previous asynchronous client, whose event loop could abort
when torn down from a worker thread. Host builds require the libcurl development
headers (`libcurl4-openssl-dev`); the cross SDK sysroot supplies them. If the
library is missing, the build intentionally fails instead of silently changing
transports. `M5APPSTORE_HTTP_TRANSPORT=curl` selects the curl subprocess transport
at runtime. Debian package downloads also use curl so interrupted downloads can
be resumed safely. Proxy environment variables are honoured by libcurl itself,
including HTTPS CONNECT tunneling.

## Backend Commands

```bash
./M5CardputerZero-AppStore --summary
./M5CardputerZero-AppStore --package-status
./M5CardputerZero-AppStore --registries
./M5CardputerZero-AppStore --regions
./M5CardputerZero-AppStore --set-region CN
./M5CardputerZero-AppStore --sync
./M5CardputerZero-AppStore --plan <app-id>
./M5CardputerZero-AppStore --install <app-id>
./M5CardputerZero-AppStore --upgrade <app-id>
./M5CardputerZero-AppStore --uninstall <app-id>
./M5CardputerZero-AppStore --prepare-package install <app-id>
./M5CardputerZero-AppStore --finalize-package install <app-id> <transaction-id>
./M5CardputerZero-AppStore --install-report-tick
```

`<app-id>` accepts either the app UUID or its `share_code` from registry metadata.

The LVGL application uses a three-stage package transaction. The unprivileged
`--prepare-package` stage downloads and verifies the package and records a
pending transaction. The UI then runs the emitted package helper command with
privileges. Finally, `--finalize-package` checks the real package state through
`dpkg-query` before updating AppStore's installed-app records. The original
`--install`, `--reinstall`, `--upgrade`, and `--uninstall` commands remain
available and use the same verification and record-update behavior.

Pending transactions are stored in the AppStore state directory using atomic
file replacement. AppStore reconciles them against the dpkg database on backend
startup and during summary refresh, so an interrupted finalize stage can be
completed after a restart. While a pending transaction still holds the lock,
`--summary` reports `WARN Package installation still running` plus
`PACKAGE_RUNNING <action> <package>`. While that flag is set the UI polls the
lightweight `--package-status` command (which only checks the pending file and
transaction lock) and refreshes the full summary once the helper exits. An interrupted transaction that
provably left the installed package state unchanged is cleared so it cannot
block later operations. A transaction remains pending when its outcome cannot be
determined; its diagnostic is reported again on the next reconciliation.

## Successful-install reporting (device side)

Requirements, request contract, statistics rules and the acceptance checklist
are maintained in [docs/installation-report-v1.md](docs/installation-report-v1.md).
This section summarizes the implemented client contract.

Timer / service entry (packaged by the parent repository, not by this
submodule):

* For the standard user-scope applaunch `.deb` that ships the executable
  native AppStore, the parent packages both user units and enables only
  `appstore.timer` (it does not enable `appstore.service` separately; the
  timer starts the oneshot):
  * `appstore.service` is `Type=oneshot` with `StartLimitIntervalSec=0`; it
    runs `/usr/share/APPLaunch/bin/M5CardputerZero-AppStore --install-report-tick`
    with no arguments and nothing stays resident between runs.
  * `appstore.timer` also sets `StartLimitIntervalSec=0` and uses
    `OnActiveSec=1s` with `AccuracySec=1s`, `OnUnitInactiveSec=30s` and
    `Unit=appstore.service`. It is enabled for login/boot; the first run starts
    after `1s` (plus up to `AccuracySec=1s` slack), and while the timer remains
    active it retriggers the oneshot 30s after the service becomes inactive.
    Each record is only sent when its own persisted `next_attempt_at` deadline
    is due (due-only retries). When no matching retryable work remains, the tick
    stops the timer, so an empty queue self-stops instead of spinning.
* After a verified successful `finalize_package` (install/reinstall/upgrade or
  startup reconciliation of a completed background install) the event is
  persisted first and, outside the package transaction lock, the user timer is
  notified immediately with a bounded non-blocking spawn of fixed argv
  `systemctl --user --no-block restart appstore.timer` (if it is already
  waiting, the restart makes it process the new event promptly). The UI and
  CLI never wait for report network I/O.
* Refresh/backfill notifications (`--summary`, `--sync` and UI refresh) only
  notify the timer when matching pending work exists (including recoverable
  legacy main/staged queues). An empty queue or one containing only unrelated or
  unsendable records (other endpoint, legacy untagged production entry,
  temporary/non-regular file) does not invoke `systemctl` at all. Newly
  enqueued or otherwise due work uses `restart`; a refresh that only sees a
  future backoff deadline uses `start`, which is a no-op when the timer is
  already active and therefore does not reset `OnActiveSec` or delay an
  existing retry task.
* `--install-report-tick` processes every due record in one pass: it is not
  limited to four entries or the old six-second batch budget. Each HTTP result
  is confirmed locally immediately before the next request (2xx deletes only
  that record, permanent failure quarantines it, retry updates its attempts and
  deadline). A single failed record never stops the rest of the scan.
  After draining the current due set, the tick rescans the queue and picks up
  newly arrived due records inside the same oneshot invocation until a fresh
  scan has no new actionable work, so a new install arriving during a slow POST
  does not wait for the next 30-second timer cycle. Each record id is processed
  at most once per tick (including failed write-backs, replaced same-id files
  and merged duplicates); already-due records are always retried later, and
  write-back failures remain local retries without re-sending the confirmed
  HTTP request in the same tick.
* The tick stops the user timer (`systemctl --user --no-block stop
  appstore.timer`) only when no matching retryable record remains. Future
  backoff/Retry-After deadlines, a busy queue/scan lock, migration errors, I/O
  errors and local write-back failures never stop the timer. After issuing stop
  it re-checks the queue while holding the mutation lock and starts the timer
  again if a new record arrived during the stop race (including concurrent
  enqueue/staging); a boot-time empty scan therefore stops the timer once. A
  single unreadable record is preserved with a redacted diagnostic and keeps
  the timer active, while other readable normal records in the same scan are
  still processed one by one and delivered; once readable again that record is
  delivered on a later tick. Unrelated, non-regular, temporary, unsendable
  legacy or non-matching-endpoint files do not keep the timer running.
* When the user timer is not available (no user systemd, non-standard state
  path, or custom/test endpoint), the previous fallback behavior is kept: the
  UI process starts its bounded background worker, and a short-lived CLI
  install spawns one detached one-shot `--flush-install-reports <state_dir>`
  helper after persisting, so installs still return without waiting for the
  network. All senders (timer tick, UI worker, CLI helper, `--summary`/`--sync`
  backfill) share `install-reports.flush.lock`; when the timer owns delivery,
  UI/CLI triggers only notify the timer instead of sending in parallel.
* `main()` calls `native_backend_shutdown()` after the UI returns; it cancels
  an in-flight UI-worker request, releases the flush lock and joins promptly,
  leaving unfinished records queued for the next UI start or timer tick.
* Closing the Store UI while the privileged helper continues: the root helper
  never writes the user report queue; it keeps the existing behavior of only
  persisting `helper_completed` in the pending transaction. For a strictly
  verified successful install/reinstall/upgrade on the standard setup, it may
  drop privileges to UID 1000 and issue only the fixed, bounded
  `systemctl --user --no-block restart appstore.timer` notification. The
  ordinary-user `--install-report-tick` (or a later UI finalize) then verifies
  the pending record and dpkg state, completes settlement and enqueueing, and
  delivers the report; UI finalize and tick are idempotent and do not
  re-report a completed transaction. If the package transaction lock is busy,
  the pending record is left untouched with a later retry opportunity and the
  timer stays active; when no user systemd manager is available, the
  notification fails harmlessly and the next AppStore startup reconciles the
  completed transaction. A completed pending record that arrives during an old
  tick's slow POST or at the stop boundary is re-checked after that tick and
  settled/enqueued, re-waking or restarting delivery as needed without the UI
  having to start again. If the tick entry itself sees a persistent retryable
  hand-off failure (for example `installed.json` or `completed-package.json`
  writes keep failing, or the transaction lock cannot be opened), that tick
  keeps pending for the normal 30s cycle, still processes other already-persisted
  due JSON files, and suppresses the timer stop so no stop/start loop resets the
  1s activation. This helper wake path is restricted to the standard
  sudo/UID-1000 default state path and cannot use custom state/endpoint or
  test overrides; it has no real-root/systemd test coverage here (the handoff
  test covers it with a non-root linker-wrapped probe that simulates
  root/SUDO_UID/getpwuid/execve and verifies fixed argv, clean environment,
  privilege drop and bounded wait; the probe does not verify real privilege
  elevation on a device).

Configuration and defaults:

* Without any environment override, successful installs are reported to
  `POST https://stats.cardputer.cc/v1/installations` with fixed User-Agent
  `CardputerZero-Store/1.0` and `Content-Type: application/json`. TLS
  certificate and hostname verification are always enforced and redirects are
  never followed.
* `M5APPSTORE_INSTALL_REPORT_URL` keeps isolated HTTPS testing working. It
  accepts `https://host[:port]` or `https://host[:port]/v1/installations`. An
  explicitly empty or invalid override disables reporting and never falls back
  to production. Test entries are bound to their explicit endpoint; switching
  endpoints never forwards old entries to the new target.
* `M5APPSTORE_INSTALL_REPORT_CA_BUNDLE` optionally selects a CA bundle for
  private/test certificates. Certificate and hostname verification always stay
  enabled, redirects are never followed, and no TLS-bypass path exists.
* `M5APPSTORE_INSTALL_REPORT_TIMEOUT` bounds one request (1..30 seconds, default
  8; the CLI fallback also truncates it by its remaining flush budget). The
  production retry schedule is 30s, 120s, 600s, then increasing exponentially,
  capped at 12 hours (43200s), with positive 0..20% random jitter. There are no
  backoff override environment variables; tests assert the production deadlines
  in the record files without waiting for the real delay, and a deterministic
  unit helper verifies the shared calculation (including jitter and the cap).
* `M5APPSTORE_INSTALL_REPORT_SERIAL_FILE` is the test-only serial injection
  override: when set, only that file is read and `/proc` is not accessed. It is
  refused (reporting disabled) whenever the selected endpoint is the
  production endpoint, so injected test serials can never report to production.
  `tests/run_tests.sh` and each standalone test entry point explicitly set
  `M5APPSTORE_INSTALL_REPORT_URL=` (empty) so fixture/real serials and fake dpkg
  runs cannot leak to production; the default endpoint is verified offline
  without network I/O.
* `M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL` is a test-only absolute path to a
  fake `systemctl` used to verify timer notification/stop/start behavior. It is
  honored only for a non-production endpoint and a non-default state directory;
  custom/test endpoint or state setups never invoke the real user `systemctl`
  and never send test data to production. The production/default state path is
  `~/.local/share/cardputerzero-appstore`.

Device behavior:

* Only the verified success path of `finalize_package` triggers reporting,
  covering install/reinstall/version changes (including downgrades using
  existing actions) and startup reconciliation of completed background
  installs; failure, cancel, uninstall, rollback, restored old version,
  duplicate finalize and browsing do not trigger a send or delete existing
  pending records. `--summary` / `--sync` still provide controlled backfill.
  The package name must come from and match the successful transaction's
  `app_snapshot.download.package` and pass strict Debian name validation;
  version numbers, UUIDs, share codes or titles are never substituted.
  Likewise the report UUID must come only from `app_snapshot.uuid` and pass
  strict canonical 8-4-4-4-12 validation; titles, share codes, ids or other
  app-key fallbacks are never used, and a missing/invalid UUID skips only the
  report without changing the successful install result.
* Device hash algorithm (byte-exact):
  `hex_lower(SHA256(UTF8("cardputerzero-store:device:v1:" + normalized_serial)))`.
  The serial is read from `/proc/device-tree/serial-number`, falling back to
  the `Serial` line in `/proc/cpuinfo`; surrounding whitespace/NUL/CR/LF are
  trimmed, hex letters lowercased, leading zeros preserved, and empty,
  all-zero, all-identical, placeholder or malformed values (including internal
  NUL) are rejected without a generic fallback. An invalid/missing serial
  pauses that report and writes a rate-limited redacted local diagnostic
  without failing the install. Raw serials, complete hashes and response
  bodies are never persisted, logged, passed on command lines or sent.
* The UTF-8 JSON body is limited to 1024 bytes and contains exactly
  `schema_version` (number `1`), `device_hash` (64 lower-case hex) and
  `package`. The canonical lowercase 8-4-4-4-12 hexadecimal application UUID
  from the settled transaction's `app_snapshot.uuid` is still validated
  strictly and identifies the local queue record/filename, but it is **not**
  included in the HTTP body (older report endpoints reject the extra `uuid`
  field). Unknown response fields are ignored and response bodies are streamed and discarded in
  constant memory without a size limit. The application UUID is validated
  strictly (uppercase input is normalized to lowercase; missing, non-string,
  malformed, path-like, nil and all-identical placeholder values are rejected)
  and is never inferred from `app_key`, title, share code or id. A missing or
  invalid UUID skips only that report (with a redacted local diagnostic and no
  queue/quarantine file) and never affects the successful install settlement.
* Storage is one event per independent file:
  `install-reports.d/<app-uuid>.json` (directory 0700, file mode 0600, atomic
  exclusive 0600 temp file then no-replace publish). For new records the
  record `id` and filename stem are the same canonical UUID, and the record
  stores `id`, `uuid`, `device_hash`, `package`, the bound endpoint, `attempts`,
  `next_attempt_at` and local `hash_version: 1`; the envelope has `entries`
  exactly one (or an equivalent flat object). There is no aggregate
  `install-reports.json` main store or mirror. Pending duplicates for the same
  `(device_hash, package, endpoint, uuid)` are idempotent and keep the
  existing record untouched (original id/uuid/attempts/deadline preserved);
  different UUIDs are never merged even when the package name is identical.
  An existing path at the target `<app-uuid>.json` occupied by another device,
  endpoint or package, a symlink/non-regular file, or an unquarantinable
  corrupt record is never overwritten or deleted: the new event is skipped
  with a redacted diagnostic and no random-suffix file is created. A corrupt
  occupant that can be safely moved to `install-reports.rejected/` is
  preserved byte-for-byte there before the new record publishes. Entries are
  only ever sent to their bound endpoint, and only a 2xx response deletes the
  file so a later install can report again.
* Unsafe filenames/path traversal are rejected, symlinks and non-regular files
  are never followed or deleted, hidden temporary files and unrelated files are
  ignored, and corrupt records are moved to the independent
  `install-reports.rejected/` quarantine with a redacted diagnostic. Legacy
  `install-reports.json` and `install-reports.staged/*.json` are migrated
  losslessly and idempotently into `install-reports.d/` while holding the
  mutation lock; old files are removed only after every record is durably
  published, migration errors preserve old bytes untouched (no overwrite/loss)
  and are retried later without duplicating already-published records, and old
  `hash_version`/endpoint isolation remains effective (untagged legacy entries
  are never sent to production). The queue directory `install-reports.d/`,
  legacy `install-reports.staged/` and quarantine directory
  `install-reports.rejected/` themselves also refuse symlinks and non-directory
  files, so external records can never be delivered, migrated, quarantined or
  deleted through a directory symlink. Unrelated or invalid staged files are
  left untouched. Legacy records created before the UUID contract have no
  `uuid` field and keep their historical random id filename; they remain
  readable/migratable. Every upload uses the original three-field payload
  (`schema_version`, `device_hash`, `package`), including new UUID records,
  whose UUID stays local-only for queue identity. Legacy records never fill a
  legacy random id into `uuid`, and an old same-package record never suppresses
  a new UUID record.
  A UUID-shaped filename without a matching `uuid` field, a filename/content
  UUID mismatch, or an invalid UUID type/value is treated as a corrupt record
  and quarantined with its original bytes preserved.
* The locked queue scan idempotently merges multiple independent files that
  describe the same pending event `(endpoint, hash_version, device_hash,
  package, uuid)` (legacy duplicate files included):
  the retained primary record keeps its original id and any valid retry
  schedule (`attempts`/`next_attempt_at`, choosing the backed-off record over a
  fresh duplicate) and duplicate files are removed only after re-verifying the
  primary and duplicate file identities/content under the mutation lock. Other
  endpoints, old `hash_version` entries and new `hash_version: 1` entries stay
  isolated and are never merged across that boundary. Per-record HTTP outcome
  write-back still re-checks the exact source file identity and fields, so a
  same-name replacement or a concurrently added file is never deleted or
  overwritten by an older snapshot.
* First enqueue never blocks indefinitely on `install-reports.lock`: it tries
  the non-blocking lock and waits at most about 200 ms for brief contention. If
  the lock is still busy the event is still persisted reliably as its own
  atomic 0600 file in `install-reports.d/<app-uuid>.json` (after a lock-free
  read-only dedupe check); no aggregate queue, staging file or random-suffix
  duplicate is written. Concurrent duplicate enqueue for the same app is
  idempotent and preserves the existing attempts/deadline, while different apps
  publish their own UUID files.
* Status handling: any 2xx removes that record immediately; 400/413/415/422
  (and other non-retryable 4xx or redirects, which are never followed) are
  permanent failures that stop automatic retries, move the original record to
  the independent `install-reports.rejected/` quarantine and write a redacted
  local diagnostic so a later corrected installation can enqueue again. 403
  (for example Cloudflare 1010) always uses the fixed User-Agent and retries
  with backoff plus a diagnostic rather than treating it as success or a
  permanent drop. 429/503 honor a valid `Retry-After` header (case-insensitive,
  non-negative seconds or standard HTTP-date; duplicate/multiple headers take
  the largest valid value, invalid/expired/overflowing values fall back to
  exponential backoff) as an absolute persisted deadline; zero seconds schedules
  at least one second to avoid a hot loop. 408, other 5xx, network/DNS/TLS
  errors, timeouts and truncated transfers retain the record and back off from
  the original failure time with jitter; persisted absolute deadlines are
  honored across restarts and refreshes, so not-yet-due failures are not resent
  on 250 ms cycles or immediate refreshes.
* UI fallback worker and CLI fallback flush use the same per-record storage and
  flush lock, confirm each record locally right after its response, preserve
  replaced records by checking file identity/content before delete/update, and
  retry local write-back without re-sending the confirmed HTTP request. The UI
  worker auto-waits for the nearest deadline and preserves unfinished records on
  exit. CLI fallback flush processes at most four due records within a six
  second monotonic budget; the timer tick ignores those old batch limits.
  Report failures never change install results, UI state or exit status.
  Queue/write-back/quarantine/staging/migration failures, missing/skipped
  reports, corrupt/unreadable records, permanent errors and invalid device
  identifiers emit rate-limited redacted local diagnostics to stderr and the
  append-only 0600 `install-reports.diagnostics.log` in the state directory,
  without polluting the CLI stdout protocol. Response bodies and raw serials
  never appear in diagnostics.
  Reliability limits: this is at-least-once delivery with known windows, not
  strict exactly-once. If the first queue write cannot be persisted (for
  example the state directory is unwritable or the disk fails), the event is
  not queued and that report may be missed; only a redacted local diagnostic
  remains. After an HTTP request is answered, if the local write-back budget
  is exhausted, the process exits/crashes, or power is lost before the 2xx
  delete or retry update is durable, the persisted record can be sent again on
  a later refresh/tick (the in-memory UI outcome is lost if the process exits
  first). Server-side `(device_hash, package)` de-duplication is therefore
  relied on for eventual counting. Spawn, systemctl wait, HTTP request, flush
  batch and write-back retry operations all have bounded budgets and can never
  block install success or UI shutdown indefinitely.

Tests and board verification are driven by `tests/run_tests.sh` and the linked
acceptance checklist. Local reporting tests only use loopback HTTPS mocks with
temporary certificates, fake package tools and an isolated fake `systemctl`;
no server `/v1/stats` read API, server secret or production endpoint is
involved. Tests observe real independent files on disk (including exact
`<uuid>.json` filename/record UUID match, three-field HTTP bodies, UUID retry/
reinstall backoff preservation, same-package distinct UUIDs, missing/malicious/
forged UUID snapshot handling, occupied UUID path safety, UUID quarantine
mismatches and legacy three-field compatibility, per-POST immediate deletion,
>4 records and >6s single tick, mixed failures, rejected
quarantine, migration interruption/failure, directory symlink refusal, single
unreadable record isolation/recovery, duplicate same-key merge, production
30/120/600/43200s backoff tiers, same-name replacement, lock/write-back faults
(CLI snapshot busy, bounded write-back lock retry/timeout, UI 200/422/500
hot-resend prevention and first-failure backoff, concurrent CLI not stealing a
pending UI request), stop-race restart, same-tick rescan/restart, late hand-off
write-failure recovery and persistent tick-entry Retry without a stop/start
reset). Permission
fault subcases are guarded by runtime probes so a root runner reports those
specific subcases as skipped instead of falsely passing them.

Standalone options:

* `python3 tests/test_install_report_e2e.py <binary> --default-serial-check`
  runs a dedicated board closed-loop from the real default serial source
  (`/proc/device-tree/serial-number`, falling back to `/proc/cpuinfo`
  `Serial`), explicitly unsets `M5APPSTORE_INSTALL_REPORT_SERIAL_FILE`, and
  uses only a temporary custom state directory, temporary CA, loopback HTTPS
  mock, fake dpkg and a logging-only fake `systemctl`. It checks the formal v1
  hash, one independent 0600 `install-reports.d/*.json`, immediate `restart`
  timer notification after finalize, one tick POST with the exact three-field
  body (numeric `schema_version=1`, `device_hash`, `package`), the
  `<uuid>.json` filename/record UUID match, record deletion and timer stop,
  with no raw serial, complete hash or response body emitted in output/logs. On a host
  without a valid hardware serial it returns distinct skip code `77` instead
  of reporting success; the normal full e2e run does not read the real
  serial. `--case NAME ...` remains available for targeted runs; unknown
  options, unknown case names, missing case arguments and mixing `--case` with
  `--default-serial-check` are rejected, and a run that executes no checks
  fails instead of printing success.
* `python3 tests/test_install_report_handoff.py <binary> --runtime-only`
  runs the board-side handoff runtime check without compiling the simulated
  root/helper probe. The normal local handoff test (without `--runtime-only`)
  still compiles and runs the linker-wrapped probe by default.

An optional manual end-to-end check with a real isolated `systemd --user`
manager can use a temporary `XDG_RUNTIME_DIR`, temporary user unit files
`appstore.timer`/`appstore.service` pointing to the built binary and a loopback
HTTPS mock/CA with a non-production `M5APPSTORE_INSTALL_REPORT_URL`; never run
that experiment against the default production state/endpoint.

Package commands produce tab-separated, machine-readable status records.
`PACKAGE_JOB` describes the privileged step, `PACKAGE_RESULT` is the verified
terminal result, `WARNING` reports a non-fatal issue such as desktop-entry
repair, and `ERROR` reports a failed operation. Consumers must determine success
from the process exit code and `PACKAGE_RESULT`, not by searching free-form
package-manager output for words such as `ERROR`.

Desktop-entry repair is best effort. Failure to find or rewrite an APPLaunch
desktop entry is reported as `WARNING` after a successful package operation and
does not change the verified package result.

Settings offers three server modes for the same catalog: **Auto**, **Default**
(GitHub), and **CN** (Alibaba Cloud OSS). `Z/C` (left/right) changes the mode;
`4` goes back and `8` syncs after the pending selection is applied.
The screen retains its dark styling, segmented selector, and read-only active
server information. Auto follows the local timezone name: the Chinese IANA
zones (`Asia/Shanghai`, `Asia/Chongqing`, `Asia/Harbin`, `Asia/Urumqi`,
`Asia/Kashgar`, `Asia/Hong_Kong`, `Asia/Macau`, `PRC`) prefer the CN mirror,
and other timezones prefer GitHub. The name is read from `TZ`,
`/etc/localtime`, or `/etc/timezone` at each sync (no network lookup and no
external IP disclosure), with `TZ` taking precedence. LaunchWizard writes
fixed-offset zones such as `Etc/GMT-8` for UTC+08:00 to `/etc/localtime` and
leaves the factory `/etc/timezone` unchanged; when `/etc/localtime` is
`Etc/GMT-8`, a Chinese zone name in `/etc/timezone` keeps the CN mirror.
Other fixed offsets prefer GitHub. In Auto mode a device set to UTC+08:00 in
LaunchWizard uses the CN mirror, as do factory devices that have not run
LaunchWizard; select Default explicitly if GitHub is required. An unusable
catalog falls back to the other built-in mirror. Explicit Default and CN
choices stay pinned regardless of the timezone.
Cached data
does not count as a successful connectivity check. Only one
server supplies the catalog at a time; custom registries and their editor are
not supported. Existing saved custom sources are normalized to the selected
built-in server, and the mode and effective server are persisted across restarts.

On the home screen, use `Z/C` (left/right) to change category and `F/X` (up/down)
to select an app. Categories include All, Installed, Updates, and the registry's
app categories; there is no Recommended category. Installed filters catalog apps
by their actual package installation state and refreshes after package
operations. Updates filters catalog apps that are installed, approved, and
installable and have a higher catalog version than the installed one, using
Debian version ordering (leading and trailing spaces and tabs are ignored).
Missing or invalid Debian versions never show as updates. Both Installed and
Updates are hidden when empty; removing the last installed app or updating the last
updatable app returns the selection to All. An app that leaves Updates while
other updates remain also returns the selection to All, keeping that app
selected when it is still in the catalog.

The home screen starts with **Updated** (most recent first, using the publication
date if no update date is available). Press `Tab` to cycle through **Published**
(newest release first), **Name** (A–Z), **Installs** (highest count first) and
back to **Updated**. The selected app stays in focus and its position is relative
to the current category. The pink count comes from the registry's `install_count`.
Apps with no reported count show `-` and sort after apps with known counts,
including zero. Ties are ordered by name and then app ID.

Long names bounce like the selected APPLaunch title: they
pause for two seconds, scroll horizontally at 40 pixels per second to the end,
pause again, and scroll back. Status-bar updates keep the current reading
position, and labels never scroll vertically. In search results only the
selected name scrolls; the others end with an ellipsis. The home screen keeps
its original layout: the app icon on the left, name and metadata on the right,
and plain-text number-key shortcuts along the bottom. Permission icons appear
only on the app details page.
Press `4` for settings, `5` for share code, `6` for search, `7` for
install/reinstall, and `8` or Enter for details. When an installed app passes
the Updates rule, the list indicates it and shortcut `7` becomes **update**,
opening the upgrade confirmation directly without visiting details.
AppStore syncs the registry
automatically when it starts. The startup screen names the current step
(connecting, updating the catalog, loading artwork, preparing apps) above a
progress bar with the registry's host, and `Tab` opens settings. If no
registry can be reached, an alert offers Exit or Settings; `Z/C` moves between
them and Enter confirms.

On the home and startup screens, a short `Esc` press opens the centered
"Hold ESC for 3s to exit." hint. Press `Esc` again or another key to dismiss
the hint without activating the page underneath. On other screens, short
`Esc` keeps its back/cancel behavior. Hold `Esc` for three seconds to exit
from any screen, including while the hint is open.

Keys play the launcher's system sounds: arrows and `F/X/Z/C` play the switch
sound on every step, including repeats while held, and Enter, Tab, a short
`Esc`, and shortcut keys play the enter sound. Typing in the share-code and
search fields is silent. A held key repeats no faster than the screen redraws,
and its sound keeps playing while the redraw waits, so the view keeps up and
stops when the key is released.

The detail page shows the app name and three rows of paired fields. Version and
maintainer appear first, followed by size and update time, then the registry
install count and the local installation status. The full description follows
the fields. Screenshots appear in vertical rows, one image per row at nearly full screen
width (300 pixels), with aspect ratio preserved. Package and category information
follow the screenshots, then a matching DEVELOPER-DECLARED caption and permission
icons, with a Not enforced by the system note below.
`F/X` scrolls the whole content area with a short glide, 24 pixels per press;
`Z/C` and `K/L` page up and down, and `N/M` jump to the start and end. Holding
a key scrolls continuously. The system
bar and bottom actions stay fixed, and status messages appear just above the
actions at any scroll position. Descriptions wrap without a height limit or
automatic scrolling. Apps without screenshots have no screenshot area. Detail
actions are `4` back, `5` screens (the full-screen viewer), `6`
install/reinstall, `7` update (also `u`), and `8` remove, shown when applicable.
The update action checks the same newer-version rule as the list: a missing app
reports `App is not installed`; an installed app that is unapproved or
non-installable reports `Only approved apps can install`; an installed,
approved, and installable app with no newer version reports `Already latest`.
After a successful removal the Store returns to the home list.
The existing full-screen screenshot viewer remains accessible through `5`, where
`Z/C` cycles images. On the details page itself those keys page through the
content.

Registry entries must provide a Debian package download:

```yaml
download:
  type: deb
  package: lofibox
  url: https://github.com/CardputerZero/packages/raw/main/pool/main/lofibox/lofibox_0.2.0-1~lofibox23_arm64.deb
  md5: 6a9798c1208e6d8bf5a9f28914160483
```

## Share Code Flow

On the AppStore home screen, press `5` to open the share code input page. Type
the code from CardputerZero Hub, then press `Enter` to jump to that app's detail
page. From there, use the normal install/reinstall flow.

## Fonts

The UI uses DejaVu Sans as its primary western font. Its glyph fallback is
Noto Sans CJK, which covers Chinese, Japanese, and Korean text while DejaVu
continues to render Latin, Greek, Cyrillic, and other western scripts. The
corresponding serif pair is also initialized for consumers that request it:
DejaVu Serif with Noto Serif CJK.

The default device paths are:

```text
/usr/share/APPLaunch/share/font/DejaVuSans.ttf
/usr/share/APPLaunch/share/font/DejaVuSerif.ttf
/usr/share/APPLaunch/share/font/NotoSansCJK-Regular.ttf
/usr/share/APPLaunch/share/font/NotoSerifCJK-Regular.ttc
```

Override paths when running on a system with a different font layout using
`M5APPSTORE_LATIN_SANS_FONT`, `M5APPSTORE_LATIN_SERIF_FONT`,
`M5APPSTORE_CJK_SANS_FONT`, and `M5APPSTORE_CJK_SERIF_FONT`.
