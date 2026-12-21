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
M5APPSTORE_STATE_DIR=/root/.local/share/cardputerzero-appstore
M5APPSTORE_APP_ROOT=/usr/share/APPLaunch
M5APPSTORE_PACKAGE_TIMEOUT=3600   # seconds, 1..7200; slow dependency downloads
M5APPSTORE_INSTALL_REPORT_URL=    # explicit HTTPS endpoint/origin; unset disables reporting
M5APPSTORE_INSTALL_REPORT_CA_BUNDLE= # optional CA bundle path; TLS verification stays enabled
M5APPSTORE_INSTALL_REPORT_TIMEOUT=5  # seconds, 1..30, bounded report request timeout
M5APPSTORE_INSTALL_REPORT_SERIAL_FILE= # test-only serial injection file; no /proc read
M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS=30  # retry backoff base; tests may lower it
M5APPSTORE_INSTALL_REPORT_BACKOFF_MAX_SECONDS=3600 # retry backoff cap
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
This section only summarizes the device configuration and implementation
behavior; the final server contract rules stay tentative until the formal
endpoint rules are confirmed.

Configuration and defaults:

* `M5APPSTORE_INSTALL_REPORT_URL` is the only way to enable reporting. It accepts
  `https://host[:port]` or `https://host[:port]/v1/installations`; when unset or
  invalid, no network reporting happens and the device identifier is not read
  or derived. There is no default production server.
* `M5APPSTORE_INSTALL_REPORT_CA_BUNDLE` optionally selects a CA bundle for
  private/test certificates. Certificate and hostname verification always stay
  enabled, redirects are never followed, and no TLS-bypass path exists.
* `M5APPSTORE_INSTALL_REPORT_TIMEOUT` bounds one request (1..30 seconds, default
  5). `M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS` (default 30) and
  `M5APPSTORE_INSTALL_REPORT_BACKOFF_MAX_SECONDS` (default 3600) control
  exponential retry backoff; tests may lower them to avoid long waits.
* `M5APPSTORE_INSTALL_REPORT_SERIAL_FILE` is the test-only serial injection
  override: when set, only that file is read and `/proc` is not accessed.

Device behavior:

* Only the verified success path of `finalize_package` (after recording the
  install, outside the transaction lock) triggers reporting, covering
  install/reinstall/upgrade and startup reconciliation; failure, uninstall,
  rollback, restored old version, duplicate finalize and browsing do not
  trigger a send or delete existing pending items. `--summary` and `--sync`
  still trigger backfill. The package name must come from and match the
  successful transaction's `app_snapshot.download.package` and pass strict
  Debian name validation.
* Device serial derivation and hashing follow the tentative section 3 rule in
  the linked document: trim whitespace/NUL, lower-case, keep leading zeroes,
  require 16 non-all-zero hex characters, then SHA-256 as lower-case hex.
  Missing or invalid serials suppress reporting without failing the install.
  The raw serial is never persisted, logged, passed on command lines or sent.
* The queue (`install-reports.json`, mode 0600, atomic exclusive 0600 temp files)
  stores per entry `id`, `device_hash`, `package`, the bound endpoint,
  `attempts` and `next_attempt_at`. Successful pending duplicates for the same
  `(device_hash, package, endpoint)` merge; entries are only ever sent to their
  bound endpoint, and successful delivery removes the entry so a later install
  can report again. Raw queue/lock/temp files are created with `O_CLOEXEC` where
  applicable, and flushes that produce no result do not rewrite or fsync the
  queue. Queue reads distinguish a missing file from an unreadable or
  malformed one; read/parse failures never rewrite, clear or overwrite the
  existing queue file.
* First enqueue never blocks indefinitely on `install-reports.lock`: it tries
  the non-blocking queue lock and waits at most 200 ms for brief normal
  contention before falling back to staging. No contention or short contention
  still uses the existing atomic main-queue update; if the lock is still busy
  and the state directory is writable, one event is published atomically as a
  single-entry queue-format JSON file with mode 0600 under
  `install-reports.staged/<event-id>.json` (same `device_hash`/`package`/
  original `endpoint`/`attempts`/`next_attempt_at` fields, never the raw
  serial). Staging is only a lock-conflict fallback; read/write errors and
  corrupt main queues keep their existing safe behavior without staging, and
  if the state directory is unwritable the best-effort enqueue is skipped
  without blocking.
* Staged files are merged into the latest main queue only while holding the
  queue lock (by the CLI before flushing or by the UI worker), deduplicating by
  `(device_hash, package, endpoint)` and preserving existing main queue ids,
  attempts, deadlines, concurrent additions and other endpoints. A staged file
  is removed only after a successful merge (or when its entry is already
  present); partial, invalid and unrelated files are ignored and never
  deleted. Merge or cleanup failure is treated as a queue error and pauses
  sends for that state until cleanup succeeds instead of resending every
  worker cycle. The UI trigger only detects staged candidates and wakes the
  worker without doing a synchronous bulk merge; an open UI worker discovers
  staged entries after lock release even when the main queue file does not
  exist, and a restarting CLI `--summary` backfills them.
* In the UI process, a report trigger starts a background worker only when the
  configured endpoint has matching pending or staged entries; it sleeps
  otherwise. The
  worker sends due entries automatically, waits for the nearest backoff
  deadline, resumes unfinished batches after a short yield (minimum 250 ms
  between cycles so `backoff=0`, lock contention, queue write failures or
  exceptions cannot hot-loop), uses non-blocking queue locks, does not hold the
  queue lock across network I/O or waits, and does not block the UI. Response
  bodies are consumed by libcurl's write callback and discarded in constant
  memory without a size cap; they are never stored or logged, so status
  classification (2xx success, network/408/429/5xx retry, 422/other
  non-retryable 4xx/redirects permanent) does not depend on response size.
  After the network phase the worker keeps uncommitted outcomes in memory
  scoped by state directory, endpoint and entry id. If the queue lock, queue
  read or atomic rewrite fails after a response, it retries only the local
  write-back without re-sending confirmed 2xx/422 entries; it re-reads the
  latest queue and merges by id, preserving concurrent additions, other
  endpoints and already-replaced records. A retryable result persists
  `attempts` once and a deadline computed from the original failure instant,
  not from the later write-back recovery. While write-back is pending the
  worker holds the non-blocking `install-reports.flush.lock` so a concurrent
  CLI/`--summary` sender cannot read the stale queue and resend the same
  entry; manual refresh wakes local write-back and backoff sleeps promptly.
  On exit, `main()` calls the backend shutdown wrapper after
  `run_appstore_app()` returns; it cancels an in-flight request with
  `curl_multi_perform`/short `curl_multi_poll`, releases the flush lock and
  joins promptly even if the queue lock is held, leaving unfinished items
  queued. Short-lived CLI commands use a single bounded flush (at most four
  due entries, one attempt per entry, six-second monotonic total budget that
  includes non-blocking queue-lock waits) and start no resident thread;
  `--summary` reconciliation triggers at most one flush. The CLI snapshot lock
  is attempted non-blockingly and yields immediately when busy; after a
  response, local write-back retries non-blockingly for brief contention
  within the remaining same budget without re-sending the request or advancing
  attempts again, and on timeout or a read/disk error abandons that write-back,
  preserves the original queue and releases `install-reports.flush.lock`.
  Retry deadlines round the failure time up to whole Unix seconds so a positive
  backoff waits at least its full configured duration (`backoff=0` remains
  immediately due). Persisted `attempts` drive backoff and not-yet-due failures
  are skipped so they do not block new due entries. Report failures never
  change install results, UI state or exit status.
  Limitation: outcomes still only in worker memory when the process exits
  before a successful write-back (or while the state directory stays
  unwritable) are not persisted; the original entry remains queued and may be
  delivered again later, relying on the server's `(device_hash, package)`
  de-duplication.

Open items are tracked in the linked document: production domain/trust roots,
final serial rules and test vectors, status-classification details, and the
final retry/backoff and dead-letter policy. Tests and board verification are
driven by `tests/run_tests.sh` (which clears inherited report environment) and
the linked acceptance checklist; no UI or privileged-helper changes are needed.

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
`Asia/Kashgar`, `Asia/Hong_Kong`, `Asia/Macau`, `PRC`) prefer the CN mirror;
every other timezone, including other UTC+08:00 zones such as
`Asia/Singapore` and the OOBE's fixed `Etc/GMT-8`, prefers GitHub. An
unusable catalog falls back to the other built-in mirror. The name is read
from `TZ`, `/etc/timezone`, or `/etc/localtime` at each sync (no network
lookup and no external IP disclosure). LaunchWizard currently stores the
UTC+08:00 choice as `Etc/GMT-8`; select CN explicitly, or set the system
timezone to `Asia/Shanghai`, if the CN mirror is required with Auto.
Explicit Default and CN choices stay pinned regardless of the timezone.
Cached data
does not count as a successful connectivity check. Only one
server supplies the catalog at a time; custom registries and their editor are
not supported. Existing saved custom sources are normalized to the selected
built-in server, and the mode and effective server are persisted across restarts.

On the home screen, use `Z/C` (left/right) to change category and `F/X` (up/down)
to select an app. Categories include All, Installed, and the registry's app
categories; there is no Recommended category. Installed filters catalog apps by
their actual package installation state and refreshes after package operations.
The Installed category is hidden when empty; removing its last app returns the
selection to All. Long names bounce like the selected APPLaunch title: they
pause for two seconds, scroll horizontally at 40 pixels per second to the end,
pause again, and scroll back. Status-bar updates keep the current reading
position, and labels never scroll vertically. In search results only the
selected name scrolls; the others end with an ellipsis. The home screen keeps
its original layout: the app icon on the left, name and metadata on the right,
and plain-text number-key shortcuts along the bottom. Permission icons appear
only on the app details page.
Press `4` for settings, `5` for share code, `6` for search, `7` for
install/reinstall, and `8` or Enter for details. When an installed app has an
available update, the list indicates it and shortcut `7` becomes **update**,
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

The detail page shows the app name, color-coded version, maintainer, size,
and update fields, the install state, and the complete description. Screenshots
follow the description in vertical rows, one image per row at nearly full screen
width (300 pixels), with aspect ratio preserved. Package and category information
follow the screenshots, then a matching PERMISSIONS caption and permission icons.
`F/X` scrolls the whole content area with a short glide, 24 pixels per press;
`Z/C` and `K/L` page up and down, and `N/M` jump to the start and end. Holding
a key scrolls continuously. The system
bar and bottom actions stay fixed, and status messages appear just above the
actions at any scroll position. Descriptions wrap without a height limit or
automatic scrolling. Apps without screenshots have no screenshot area. Detail actions are `4` back,
`5` screens (the full-screen viewer), `6` install/reinstall, `7` update, and
`8` remove, shown when applicable. After a successful removal the Store returns
to the home list.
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
