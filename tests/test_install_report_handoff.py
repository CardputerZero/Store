#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

"""Regression tests for background-helper install report hand-off.

Covers:
  * `--install-report-tick` settling one strictly verified completed
    install/reinstall/upgrade pending transaction and delivering the same
    single report event in the same tick (without recursively restarting the
    timer);
  * follow-up UI finalize returning success without a duplicate report, and
    concurrent UI finalize / repeated ticks producing exactly one enqueue;
  * incomplete, failed, cancelled, uninstall, rollback/restore, wrong-version,
    snapshot-mismatched, malformed, symlink and unknown-dpkg-state pending
    records leaving pending untouched and producing no report event;
  * busy transaction-lock budget and recovery without wrongly stopping the
    timer, and no-pending ticks not invoking dpkg or creating cache/temp
    side effects;
  * late `helper_completed` success pending records arriving during a slow
    POST or at the timer stop boundary are handed off after the tick, enqueue
    exactly one report event and restore/restart the timer without waiting for
    the foreground UI or the regular 30s cycle; transaction-lock busy and
    temporary installed/completed write failures preserve pending and restore
    the stopped timer, while wrong-version/unknown-dpkg/failed/cancelled/
    rollback/malformed late pending records never wake the timer or enqueue;
  * the privileged helper's fixed-command user timer wake via a non-root
    linker-wrapped probe that simulates root/SUDO_UID/getpwuid/execve, verifies
    fixed argv + clean restricted env + privilege drop + bounded child reap,
    and confirms the negative identity/path/action/outcome cases never wake.

No real user systemd timer, real package manager, or production endpoint is
touched.
"""

import fcntl
import hashlib
import importlib.util
import json
import os
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


HERE = Path(__file__).resolve().parent
PROJECT_DIR = HERE.parent
SERIAL_HASH_PREFIX = "cardputerzero-store:device:v1:"
SERIAL_A_CLEAN = "00001234abcdef01"
SERIAL_A_RAW = b" 00001234ABCDEF01 \r\n\x00"
HASH_A = hashlib.sha256((SERIAL_HASH_PREFIX + SERIAL_A_CLEAN).encode("ascii")).hexdigest()
REPORT_UA = "CardputerZero-Store/1.0"
SERIAL_LEAKS = [SERIAL_A_CLEAN, SERIAL_A_CLEAN.upper()]

checks = 0
ALL_OUTPUT = []


def check(condition, message):
    global checks
    checks += 1
    if not condition:
        raise AssertionError(message)


def load_e2e():
    spec = importlib.util.spec_from_file_location(
        "appstore_handoff_e2e_fixture", str(HERE / "test_install_report_e2e.py"))
    if spec is None or spec.loader is None:
        raise RuntimeError("cannot import test_install_report_e2e.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


E2E = load_e2e()


def read_lines(path):
    path = Path(path)
    if not path.exists():
        return []
    return [line for line in path.read_text(encoding="utf-8").splitlines() if line]


def reset_server(fixture, status=200):
    fixture.server.status = status
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.extra_header_items = []
    fixture.server.response_body = b""
    fixture.server.declared_body_length = None
    fixture.server.chunk_size = 0
    fixture.server.chunk_delay = 0.0
    fixture.server.before_response = None
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()


def make_fake_systemctl(case, label="systemctl", stop_body=""):
    log = case.directory / (label + ".log")
    path = case.directory / ("fake-" + label)
    script = (
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> " + shlex.quote(str(log)) + "\n"
    )
    if stop_body:
        script += (
            "if [ \"$3\" = \"stop\" ]; then\n"
            + stop_body.rstrip("\n") + "\n"
            "fi\n"
        )
    script += "exit 0\n"
    path.write_text(script, encoding="utf-8")
    os.chmod(path, 0o755)
    return path, log, {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(path)}


def validate_report(record, expected_hash, expected_package, expected_uuid=None):
    check(record["method"] == "POST", "report must use POST")
    check(record["path"] == "/v1/installations",
          "report path must be /v1/installations, got " + record["path"])
    headers = record["headers"]
    check(headers.get("content-type") == "application/json",
          "Content-Type must be application/json, got " + repr(headers.get("content-type")))
    check(headers.get("user-agent") == REPORT_UA,
          "User-Agent must be {}, got {}".format(REPORT_UA, repr(headers.get("user-agent"))))
    body = record["body"]
    check(isinstance(body, bytes) and 0 < len(body) <= 1024,
          "body must be UTF-8 JSON within 1024 bytes")
    parsed = json.loads(body.decode("utf-8"))
    expected_keys = {"schema_version", "device_hash", "package"}
    check(isinstance(parsed, dict) and set(parsed.keys()) == expected_keys,
          "body keys mismatch: expected {}, got {}".format(
              sorted(expected_keys), repr(parsed)))
    check(type(parsed["schema_version"]) is int and parsed["schema_version"] == 1,
          "schema_version must be numeric 1")
    check(parsed["device_hash"] == expected_hash,
          "device_hash mismatch: {} != {}".format(parsed["device_hash"], expected_hash))
    check(parsed["package"] == expected_package,
          "package mismatch: {} != {}".format(parsed["package"], expected_package))
    check("uuid" not in parsed,
          "request body must not include the local queue uuid")
    if expected_uuid is not None:
        check(E2E.is_valid_uuid_text(expected_uuid),
              "expected uuid must be canonical UUID shape")
    for leak in SERIAL_LEAKS:
        check(leak.encode("ascii") not in body, "raw serial leaked into body")
        check(leak not in record["path"], "raw serial leaked into path")
        for name, value in record["header_items"]:
            check(leak.lower() not in value.lower(),
                  "raw serial leaked into header " + name)


def queue_entry(entry_id, package, endpoint):
    return {
        "id": entry_id,
        "device_hash": HASH_A,
        "package": package,
        "endpoint": endpoint,
        "attempts": 0,
        "next_attempt_at": 0,
        "hash_version": 1,
    }


def write_record_atomic(path, entry):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name("." + path.name + ".handofftmp")
    temporary.write_text(
        json.dumps({"schema_version": 1, "entries": [entry]}, indent=2) + "\n",
        encoding="utf-8",
    )
    os.chmod(temporary, 0o600)
    temporary.replace(path)


def read_record(path):
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    check(isinstance(data, dict) and data.get("schema_version") == 1,
          "bad record envelope in " + str(path))
    entries = data.get("entries")
    check(isinstance(entries, list) and len(entries) == 1,
          "record must contain one event: " + str(path))
    return entries[0]


def pending_snapshot(path):
    path = Path(path)
    if path.is_symlink():
        return ("symlink", os.readlink(path))
    if path.exists():
        if path.is_file():
            return ("file", path.read_bytes())
        return ("other", None)
    return ("missing", None)


def pending_for(case, tx, action="install", package="demo-package", expected="1.2.0",
                previous_installed=False, previous_version="", helper_completed=True,
                app_snapshot=None, extra=None):
    case.write_pending(
        tx, action=action, package=package, expected=expected,
        previous_installed=previous_installed, previous_version=previous_version,
        helper_completed=helper_completed, app_snapshot=app_snapshot, extra=extra)


def test_tick_success_actions(fixture):
    scenarios = [
        ("install", False, "", "handoff-install", "1.2.0"),
        ("reinstall", True, "1.2.0", "handoff-reinstall", "1.2.0"),
        ("upgrade", True, "1.1.0", "handoff-upgrade", "1.3.0"),
    ]
    for action, previously_installed, previous_version, package, expected in scenarios:
        reset_server(fixture, 200)
        case = fixture.case("handoff-success-" + action)
        case.set_dpkg({package: expected})
        tx = "tx-handoff-" + action
        pending_for(
            case, tx, action=action, package=package, expected=expected,
            previous_installed=previously_installed, previous_version=previous_version,
            app_snapshot=case.app_snapshot(package=package, version=expected))
        check(not case.queue_dir().exists(), action + " queue must not exist before tick")
        fake, log, tenv = make_fake_systemctl(case)
        result = case.run(["--install-report-tick"], extra_env=tenv)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0, action + " tick failed: " + result.output)
        check(not case.pending_path().exists(), action + " pending must be finalized")
        installed = case.installed()
        app_uuid = E2E.app_uuid_for_package(package)
        check(app_uuid in installed and installed[app_uuid]["package"] == package,
              action + " must update installed record")
        check(installed[app_uuid]["version"] == expected,
              action + " installed version mismatch")
        check(case.record_paths() == [], action + " tick must deliver and remove record")
        check(fixture.server.request_count(package) == 1,
              action + " tick must send exactly one report, got {}".format(
                  fixture.server.request_count(package)))
        validate_report(fixture.server.requests[-1], HASH_A, package, app_uuid)
        check(read_lines(log) == ["--user --no-block stop appstore.timer"],
              action + " tick must stop timer once without recursive restart, got {}".format(
                  read_lines(log)))
        # A later UI finalize of the same transaction must still return success
        # from completed-package.json and must not enqueue/report a second event.
        follow = case.run(
            ["--finalize-package", action, app_uuid, tx], extra_env=tenv)
        ALL_OUTPUT.append(follow.output)
        check(follow.rc == 0, action + " follow-up finalize failed: " + follow.output)
        check("PACKAGE_RESULT\t{}\t{}\t{}\t{}".format(
                  action, app_uuid, package, expected) in follow.output,
              action + " follow-up finalize must return PACKAGE_RESULT: " + follow.output)
        check(fixture.server.request_count(package) == 1,
              action + " follow-up finalize must not duplicate report")
        check(case.record_paths() == [], action + " follow-up finalize must not queue")
        check(read_lines(log) == ["--user --no-block stop appstore.timer"],
              action + " follow-up finalize must not notify restart")
    # Report event fields / retry persistence match the normal finalize shape.
    reset_server(fixture, 500)
    case = fixture.case("handoff-record-shape")
    case.set_dpkg({"shape-package": "1.0.0"})
    pending_for(case, "tx-shape", package="shape-package", expected="1.0.0",
                app_snapshot=case.app_snapshot(package="shape-package", version="1.0.0"))
    fake, log, tenv = make_fake_systemctl(case)
    result = case.run(["--install-report-tick"], extra_env=tenv)
    check(result.rc == 0, "shape tick failed: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 1, "500 response must retain one record: {}".format(entries))
    entry = entries[0]
    expected_keys = {"id", "uuid", "device_hash", "package", "endpoint", "attempts",
                     "next_attempt_at", "hash_version"}
    check(set(entry.keys()) == expected_keys,
          "record fields mismatch: {}".format(sorted(entry.keys())))
    shape_uuid = E2E.app_uuid_for_package("shape-package")
    check(entry["id"] == shape_uuid and entry["uuid"] == shape_uuid and
          entry["device_hash"] == HASH_A and entry["package"] == "shape-package" and
          entry["endpoint"] == fixture.server.url() and entry["attempts"] == 1 and
          entry["hash_version"] == 1,
          "record content mismatch: {}".format(entry))
    check(case.record_paths()[0].name == shape_uuid + ".json",
          "handoff record filename must be <uuid>.json")
    validate_report(fixture.server.requests[-1], HASH_A, "shape-package",
                    shape_uuid)
    check(read_lines(log) == [],
          "retryable record must keep timer active, got {}".format(read_lines(log)))


def expect_unchanged_pending(fixture, name, setup, check_stop=True):
    reset_server(fixture, 200)
    case = fixture.case(name)
    setup(case)
    before = pending_snapshot(case.pending_path())
    fake, log, tenv = make_fake_systemctl(case)
    result = case.run(["--install-report-tick"], extra_env=tenv)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, name + " tick failed: " + result.output)
    check(fixture.server.request_count() == 0, name + " must not send a report")
    check(case.record_paths() == [], name + " must not enqueue a record")
    after = pending_snapshot(case.pending_path())
    check(after == before, name + " must not delete or modify pending: {!r} != {!r}".format(
        before, after))
    check(not (case.state / "installed.json").exists(),
          name + " must not write installed records")
    if check_stop:
        check(read_lines(log) == ["--user --no-block stop appstore.timer"],
              name + " invalid pending must not block normal tick/stop, got {}".format(
                  read_lines(log)))
    return case, log


def test_tick_negative_pending(fixture):
    def incomplete(case):
        case.set_dpkg({"demo-package": "1.2.0"})
        pending_for(case, "tx-incomplete", helper_completed=False)

    def failed(case):
        case.set_dpkg({"demo-package": "1.2.0"})
        pending_for(case, "tx-failed", helper_completed=True,
                    extra={"helper_failed": True, "helper_exit_code": 1})

    def uninstall(case):
        case.set_dpkg({})
        pending_for(case, "tx-uninstall", action="uninstall",
                    previous_installed=True, previous_version="1.2.0")

    def rollback(case):
        case.set_dpkg({})
        pending_for(case, "tx-rollback", helper_completed=True,
                    extra={"repair_requested": True, "repair_completed": True,
                           "repair_outcome": "rolled_back"})

    def restored(case):
        case.set_dpkg({"demo-package": "1.1.0"})
        pending_for(case, "tx-restored", action="upgrade", expected="1.2.0",
                    previous_installed=True, previous_version="1.1.0",
                    helper_completed=True,
                    extra={"repair_requested": True, "repair_completed": True,
                           "repair_outcome": "restored"})

    def wrong_version(case):
        case.set_dpkg({"demo-package": "1.1.0"})
        pending_for(case, "tx-wrong-version", expected="1.2.0")

    def snapshot_mismatch(case):
        case.set_dpkg({"demo-package": "1.2.0"})
        pending_for(case, "tx-snapshot-mismatch", expected="1.2.0",
                    app_snapshot=case.app_snapshot(package="other-package", version="1.2.0"))

    def snapshot_missing_key(case):
        case.set_dpkg({"demo-package": "1.2.0"})
        snapshot = case.app_snapshot()
        snapshot.pop("uuid", None)
        snapshot.pop("share_code", None)
        snapshot.pop("title", None)
        pending_for(case, "tx-snapshot-missing-key", expected="1.2.0",
                    app_snapshot=snapshot)

    def unknown_state(case):
        case.set_dpkg_raw({"demo-package": {"version": "1.2.0", "query_error": True}})
        pending_for(case, "tx-unknown-state", expected="1.2.0")

    def cancelled(case):
        case.set_dpkg({"demo-package": "1.2.0"})
        pending_for(case, "tx-cancel")
        (case.state / "package-cancel").write_text("tx-cancel\n", encoding="utf-8")

    def malformed(case):
        case.state.mkdir(parents=True, exist_ok=True)
        case.pending_path().write_text("{broken json\n", encoding="utf-8")

    def symlink_pending(case):
        target = case.directory / "outside-pending.json"
        target.write_text(json.dumps({
            "schema_version": 2,
            "transaction_id": "tx-symlink",
            "action": "install",
            "app_id": E2E.APP_UUID_DEMO,
            "package": "demo-package",
            "expected_package_version": "1.2.0",
            "helper_completed": True,
            "app_snapshot": case.app_snapshot(),
        }), encoding="utf-8")
        case.pending_path().parent.mkdir(parents=True, exist_ok=True)
        os.symlink(str(target), str(case.pending_path()))

    for name, setup in [
        ("handoff-incomplete", incomplete),
        ("handoff-failed", failed),
        ("handoff-uninstall", uninstall),
        ("handoff-rollback", rollback),
        ("handoff-restored", restored),
        ("handoff-wrong-version", wrong_version),
        ("handoff-snapshot-mismatch", snapshot_mismatch),
        ("handoff-snapshot-missing-key", snapshot_missing_key),
        ("handoff-unknown-state", unknown_state),
        ("handoff-cancelled", cancelled),
        ("handoff-malformed", malformed),
        ("handoff-symlink", symlink_pending),
    ]:
        start = time.monotonic()
        case, _ = expect_unchanged_pending(fixture, name, setup)
        elapsed = time.monotonic() - start
        check(elapsed < 4.0, name + " tick must stay bounded, took {:.2f}s".format(elapsed))
        if name == "handoff-symlink":
            check(case.pending_path().is_symlink(), "symlink pending must remain a symlink")
            check((case.directory / "outside-pending.json").exists(),
                  "symlink target must not be removed")

    # Invalid pending must not block a normal due record from being delivered.
    reset_server(fixture, 200)
    case = fixture.case("handoff-invalid-does-not-block")
    case.state.mkdir(parents=True, exist_ok=True)
    case.pending_path().write_text("{broken json\n", encoding="utf-8")
    before = pending_snapshot(case.pending_path())
    write_record_atomic(
        case.queue_dir() / "normal-due-id.json",
        queue_entry("normal-due-id", "normal-due-package", fixture.server.url()))
    fake, log, tenv = make_fake_systemctl(case)
    result = case.run(["--install-report-tick"], extra_env=tenv)
    check(result.rc == 0, "invalid pending + due record tick failed: " + result.output)
    check(fixture.server.request_count("normal-due-package") == 1,
          "invalid pending must not block normal report delivery")
    validate_report(fixture.server.requests[-1], HASH_A, "normal-due-package")
    check(case.record_paths() == [], "normal due record must be removed after delivery")
    check(pending_snapshot(case.pending_path()) == before,
          "invalid pending must stay untouched")
    check(read_lines(log) == ["--user --no-block stop appstore.timer"],
          "normal delivery must still stop timer after draining")


def test_tick_lock_busy_and_recovery(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-lock-busy")
    case.set_dpkg({"busy-package": "1.0.0"})
    tx = "tx-lock-busy"
    pending_for(case, tx, package="busy-package", expected="1.0.0",
                app_snapshot=case.app_snapshot(package="busy-package", version="1.0.0"))
    pending_before = pending_snapshot(case.pending_path())
    due_path = case.queue_dir() / "busy-other-id.json"
    write_record_atomic(
        due_path,
        queue_entry("busy-other-id", "busy-other-package", fixture.server.url()))
    due_bytes = due_path.read_bytes()
    fake, log, tenv = make_fake_systemctl(case)
    lock_fd = os.open(str(case.state / "package-transaction.lock"),
                      os.O_CREAT | os.O_RDWR, 0o644)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        started = time.monotonic()
        result = case.run(["--install-report-tick"], extra_env=tenv)
        elapsed = time.monotonic() - started
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0, "busy tick failed: " + result.output)
        check(elapsed < 2.0,
              "busy lock tick must return promptly, took {:.2f}s".format(elapsed))
        check(pending_snapshot(case.pending_path()) == pending_before,
              "busy lock must leave pending untouched")
        check(fixture.server.request_count() == 0,
              "busy lock tick must not send before pending is settled")
        check(read_lines(log) == [],
              "busy lock tick must not stop timer, got {}".format(read_lines(log)))
        check(due_path.exists() and due_path.read_bytes() == due_bytes,
              "busy lock tick must preserve other due records for retry")
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    result = case.run(["--install-report-tick"], extra_env=tenv)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "lock recovery tick failed: " + result.output)
    check(not case.pending_path().exists(), "recovery tick must finalize pending")
    check(case.record_paths() == [], "recovery tick must deliver both records")
    check(fixture.server.request_count("busy-package") == 1,
          "recovery tick must report completed install once")
    check(fixture.server.request_count("busy-other-package") == 1,
          "recovery tick must deliver previously blocked due record")
    for package in ("busy-package", "busy-other-package"):
        records = [r for r in fixture.server.snapshot_requests()
                   if json.loads(r["body"].decode("utf-8"))["package"] == package]
        check(len(records) == 1, "expected one request for " + package)
        expected_uuid = (E2E.app_uuid_for_package(package)
                         if package == "busy-package" else None)
        validate_report(records[0], HASH_A, package, expected_uuid)
    check(read_lines(log) == ["--user --no-block stop appstore.timer"],
          "recovery tick must stop timer once, got {}".format(read_lines(log)))


def test_tick_invalid_uuid_settles_without_report(fixture):
    marker = "BAD-HANDOFF-UUID-../../marker"
    variants = [
        ("missing", lambda snapshot: snapshot.pop("uuid", None)),
        ("null", lambda snapshot: snapshot.__setitem__("uuid", None)),
        ("number", lambda snapshot: snapshot.__setitem__("uuid", 42)),
        ("path-marker", lambda snapshot: snapshot.__setitem__("uuid", marker)),
        ("nil", lambda snapshot: snapshot.__setitem__(
            "uuid", "00000000-0000-0000-0000-000000000000")),
    ]
    for label, mutate in variants:
        reset_server(fixture, 200)
        case = fixture.case("handoff-invalid-uuid-" + label)
        package = "handoff-uuid-" + label
        case.set_dpkg({package: "1.0.0"})
        snapshot = case.app_snapshot(package=package, version="1.0.0")
        mutate(snapshot)
        pending_for(case, "tx-handoff-uuid-" + label, package=package,
                    expected="1.0.0", app_snapshot=snapshot)
        fake, log, tenv = make_fake_systemctl(case)
        result = case.run(["--install-report-tick"], extra_env=tenv)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0,
              label + " invalid-uuid handoff tick failed: " + result.output)
        check(not case.pending_path().exists(),
              label + " invalid UUID must not prevent settlement")
        installed = case.installed()
        check(any(isinstance(item, dict) and item.get("package") == package and
                  item.get("version") == "1.0.0"
                  for item in installed.values()),
              label + " invalid UUID settlement must persist installed record: {}".format(
                  installed))
        check(case.record_paths() == [],
              label + " invalid UUID must not enqueue a report file")
        check(fixture.server.request_count() == 0,
              label + " invalid UUID must not send a report")
        check(not (case.state / "install-reports.rejected").exists(),
              label + " invalid UUID must not create quarantine files")
        check(read_lines(log) == ["--user --no-block stop appstore.timer"],
              label + " invalid UUID must not wake/restart timer: {}".format(
                  read_lines(log)))
        diagnostics = E2E.diagnostics_text(case)
        check("snapshot uuid missing or invalid" in diagnostics and
              "install-report" in diagnostics,
              label + " invalid UUID must leave a redacted diagnostic")
        check(marker not in diagnostics and marker not in result.output,
              label + " malicious UUID marker must not be logged")


def test_tick_concurrent_and_repeated(fixture):
    for index in range(2):
        reset_server(fixture, 200)
        case = fixture.case("handoff-concurrent-{}".format(index))
        package = "concurrent-package-{}".format(index)
        tx = "tx-concurrent-{}".format(index)
        case.set_dpkg({package: "1.0.0"})
        pending_for(case, tx, package=package, expected="1.0.0",
                    app_snapshot=case.app_snapshot(package=package, version="1.0.0"))
        fake, log, tenv = make_fake_systemctl(case)
        env = dict(case.env)
        env.update(tenv)
        concurrent_uuid = E2E.app_uuid_for_package(package)
        tick = subprocess.Popen([str(fixture.binary), "--install-report-tick"],
                                env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        finalize = subprocess.Popen(
            [str(fixture.binary), "--finalize-package", "install",
             concurrent_uuid, tx],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        tick_out, tick_err = tick.communicate(timeout=15)
        finalize_out, finalize_err = finalize.communicate(timeout=15)
        combined_tick = tick_out + tick_err
        combined_finalize = finalize_out + finalize_err
        ALL_OUTPUT.append(combined_tick.decode("utf-8", "replace"))
        ALL_OUTPUT.append(combined_finalize.decode("utf-8", "replace"))
        check(tick.returncode == 0, "concurrent tick failed: " + repr(combined_tick))
        check(finalize.returncode == 0, "concurrent finalize failed: " + repr(combined_finalize))
        check(("PACKAGE_RESULT\tinstall\t{}\t{}\t1.0.0".format(
                  concurrent_uuid, package)).encode()
              in combined_finalize,
              "later UI finalize must receive success PACKAGE_RESULT: " + repr(combined_finalize))
        check(not case.pending_path().exists(), "concurrent run must finalize pending once")
        if fixture.server.request_count(package) == 0:
            # The UI may have won the transaction lock, leaving our earlier
            # tick skipped with the single record queued for the next tick.
            check(len(case.record_paths()) <= 1,
                  "concurrent run must enqueue at most one record")
            result = case.run(["--install-report-tick"], extra_env=tenv)
            ALL_OUTPUT.append(result.output)
            check(result.rc == 0, "follow-up tick failed: " + result.output)
        check(fixture.server.request_count(package) == 1,
              "concurrent UI finalize/tick must produce exactly one report, got {}".format(
                  fixture.server.request_count(package)))
        check(case.record_paths() == [], "concurrent report must be removed after delivery")
        validate_report(fixture.server.requests[-1], HASH_A, package,
                        concurrent_uuid)

    # Two concurrent ticks on one completed pending must also enqueue once.
    reset_server(fixture, 200)
    case = fixture.case("handoff-two-ticks")
    case.set_dpkg({"two-tick-package": "1.0.0"})
    pending_for(case, "tx-two-ticks", package="two-tick-package", expected="1.0.0",
                app_snapshot=case.app_snapshot(package="two-tick-package", version="1.0.0"))
    fake, log, tenv = make_fake_systemctl(case)
    env = dict(case.env)
    env.update(tenv)
    processes = [
        subprocess.Popen([str(fixture.binary), "--install-report-tick"],
                         env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        for _ in range(2)
    ]
    for process in processes:
        out, err = process.communicate(timeout=15)
        ALL_OUTPUT.append((out + err).decode("utf-8", "replace"))
        check(process.returncode == 0, "concurrent tick failed: " + repr(out + err))
    check(not case.pending_path().exists(), "two ticks must finalize pending once")
    check(fixture.server.request_count("two-tick-package") == 1,
          "two concurrent ticks must produce one report, got {}".format(
              fixture.server.request_count("two-tick-package")))
    check(case.record_paths() == [], "two ticks must leave queue empty")
    two_tick_uuid = E2E.app_uuid_for_package("two-tick-package")
    validate_report(fixture.server.requests[-1], HASH_A, "two-tick-package",
                    two_tick_uuid)


def test_tick_queue_lock_busy_handoff(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-queue-lock-busy")
    case.set_dpkg({"queue-busy-package": "1.0.0"})
    pending_for(case, "tx-queue-busy", package="queue-busy-package", expected="1.0.0",
                app_snapshot=case.app_snapshot(package="queue-busy-package", version="1.0.0"))
    fake, log, tenv = make_fake_systemctl(case)
    lock_fd = os.open(str(case.state / "install-reports.lock"),
                      os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        started = time.monotonic()
        result = case.run(["--install-report-tick"], extra_env=tenv)
        elapsed = time.monotonic() - started
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0, "queue-lock-busy tick failed: " + result.output)
        check(elapsed < 2.0,
              "queue-lock-busy handoff tick must stay bounded, took {:.2f}s".format(elapsed))
        check(not case.pending_path().exists(),
              "queue lock busy must not prevent completed pending finalization")
        check(len(case.record_paths()) == 1,
              "queue lock busy must preserve the independent enqueued record")
        check(fixture.server.request_count() == 0,
              "queue lock busy tick must not send requests")
        check(read_lines(log) == [],
              "queue lock busy tick must not stop timer, got {}".format(read_lines(log)))
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    result = case.run(["--install-report-tick"], extra_env=tenv)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "queue lock recovery tick failed: " + result.output)
    check(case.record_paths() == [], "queue lock recovery tick must deliver record")
    check(fixture.server.request_count("queue-busy-package") == 1,
          "queue lock recovery tick must send once")
    queue_busy_uuid = E2E.app_uuid_for_package("queue-busy-package")
    validate_report(fixture.server.requests[-1], HASH_A, "queue-busy-package",
                    queue_busy_uuid)
    check(read_lines(log) == ["--user --no-block stop appstore.timer"],
          "queue lock recovery tick must stop timer once, got {}".format(read_lines(log)))


def test_tick_empty_and_args(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-no-pending")
    marker_bin = case.directory / "marker-bin"
    marker_bin.mkdir(parents=True, exist_ok=True)
    tool_marker = case.directory / "tool-called.log"
    for name in ("dpkg-query", "dpkg", "dpkg-deb", "curl", "apt-get"):
        script = marker_bin / name
        script.write_text(
            "#!/bin/sh\n"
            "printf '%s\\n' " + shlex.quote(name) + " >> " + shlex.quote(str(tool_marker)) + "\n"
            "exit 99\n",
            encoding="utf-8",
        )
        os.chmod(script, 0o755)
    stale_paths = []
    old_time = time.time() - 7200
    for name in ("installed.json.tmp", "pending-package.json.tmp"):
        stale = case.state / name
        stale.write_text("{}\n", encoding="utf-8")
        os.utime(stale, (old_time, old_time))
        stale_paths.append(stale)
    fake, log, tenv = make_fake_systemctl(case)
    extra = dict(tenv)
    extra["PATH"] = str(marker_bin) + os.pathsep + case.env["PATH"]
    result = case.run(["--install-report-tick"], extra_env=extra)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "empty tick failed: " + result.output)
    check(not tool_marker.exists(),
          "empty tick must not invoke dpkg/apt/curl: " + (
              tool_marker.read_text(encoding="utf-8") if tool_marker.exists() else ""))
    check(fixture.server.request_count() == 0, "empty tick must not send requests")
    check(read_lines(log) == ["--user --no-block stop appstore.timer"],
          "empty tick must stop timer once, got {}".format(read_lines(log)))
    for stale in stale_paths:
        check(stale.exists(), "empty tick must not clean temporary file " + str(stale))
    for name in ("icons", "screenshots", "downloads"):
        check(not (case.cache / name).exists(),
              "empty tick must not create cache directory " + name)
    for name in ("pending-package.json", "installed.json", "completed-package.json",
                 "registries.json"):
        check(not (case.state / name).exists(),
              "empty tick must not create unrelated state file " + name)
    check(not case.queue_dir().exists(), "empty tick must not create report queue dir")

    # Extra arguments must still be rejected before the hand-off runs.
    reset_server(fixture, 200)
    case = fixture.case("handoff-extra-args")
    case.set_dpkg({"demo-package": "1.2.0"})
    pending_for(case, "tx-extra-args")
    before = pending_snapshot(case.pending_path())
    fake, log, tenv = make_fake_systemctl(case)
    result = case.run(["--install-report-tick", "extra"], extra_env=tenv)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 2, "tick with extra args must return 2, got {}".format(result.rc))
    check(pending_snapshot(case.pending_path()) == before,
          "rejected tick invocation must not touch pending")
    check(fixture.server.request_count() == 0, "rejected tick must not send reports")
    check(case.record_paths() == [], "rejected tick must not enqueue records")
    check(read_lines(log) == [], "rejected tick must not call systemctl")
    check(not (case.state / "installed.json").exists(),
          "rejected tick must not finalize pending")


def pending_payload(case, tx, action="install", package="demo-package", expected="1.2.0",
                    previous_installed=False, previous_version="", helper_completed=True,
                    app_snapshot=None, extra=None):
    if app_snapshot is None:
        app_snapshot = case.app_snapshot(package=package, version=expected)
    pending = {
        "schema_version": 2,
        "transaction_id": tx,
        "action": action,
        "app_id": E2E.app_uuid_for_package(package),
        "package": package,
        "created_at": "2026-01-01T00:00:00+0000",
        "helper_completed": helper_completed,
        "previously_installed": previous_installed,
        "previous_version": previous_version,
        "expected_version": expected,
        "expected_package_version": expected,
        "deb_path": str(case.cache / "downloads" / "demo.deb"),
        "app_snapshot": app_snapshot,
    }
    if action == "uninstall":
        pending.pop("expected_package_version", None)
    if extra:
        pending.update(extra)
    return pending


def late_pending_source(case, label, payload):
    source = case.directory / (label + "-pending-source.json")
    if isinstance(payload, bytes):
        source.write_bytes(payload)
    elif isinstance(payload, str):
        source.write_text(payload, encoding="utf-8")
    else:
        source.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    os.chmod(source, 0o600)
    return source


def copy_pending_on_stop_body(case, source):
    marker = Path(str(source) + ".injected")
    return (
        "  if [ ! -f " + shlex.quote(str(marker)) + " ]; then\n"
        "    cp " + shlex.quote(str(source)) + " " +
        shlex.quote(str(case.pending_path())) + "\n"
        "    chmod 600 " + shlex.quote(str(case.pending_path())) + "\n"
        "    touch " + shlex.quote(str(marker)) + "\n"
        "  fi"
    )


def validate_reports_for_package(fixture, package, expected_uuid=None):
    records = [record for record in fixture.server.snapshot_requests()
               if json.loads(record["body"].decode("utf-8")).get("package") == package]
    check(len(records) == 1,
          "package {} must be reported exactly once, got {}".format(package, len(records)))
    validate_report(records[0], HASH_A, package, expected_uuid)


def test_tick_late_handoff_after_slow_post(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-late-slow-post")
    old_package = "late-slow-old-package"
    late_package = "late-slow-new-package"
    late_tx = "tx-late-slow"
    case.set_dpkg({old_package: "1.0.0", late_package: "1.0.0"})
    endpoint = fixture.server.url()
    write_record_atomic(
        case.queue_dir() / "late-slow-old-id.json",
        queue_entry("late-slow-old-id", old_package, endpoint))
    late_json = json.dumps(
        pending_payload(case, late_tx, package=late_package, expected="1.0.0"),
        indent=2) + "\n"
    late_written = threading.Event()

    def during_slow_post(record):
        if late_written.is_set():
            return
        parsed = json.loads(record["body"].decode("utf-8"))
        check(parsed.get("package") == old_package,
              "slow POST hook must run for the original report")
        case.pending_path().write_text(late_json, encoding="utf-8")
        os.chmod(case.pending_path(), 0o600)
        late_written.set()

    fixture.server.delay = 0.45
    fixture.server.before_response = during_slow_post
    fake, log, tenv = make_fake_systemctl(case)
    try:
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    finally:
        fixture.server.before_response = None
        fixture.server.delay = 0.0
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "slow POST late-pending tick failed: " + result.output)
    check(late_written.is_set(),
          "late pending must arrive while the original POST is in flight")
    check(not case.pending_path().exists(),
          "post-tick hand-off must settle the late completed pending")
    installed = case.installed()
    late_uuid = E2E.app_uuid_for_package(late_package)
    check(installed.get(late_uuid, {}).get("package") == late_package and
          installed.get(late_uuid, {}).get("version") == "1.0.0",
          "late completed install must be recorded once: {}".format(installed))
    paths = case.record_paths()
    check(len(paths) == 1, "late install must enqueue one report event")
    entry = read_record(paths[0])
    check(entry["package"] == late_package and entry["attempts"] == 0,
          "late report event must be persisted before delivery: {}".format(entry))
    check(entry["id"] == late_uuid and entry["uuid"] == late_uuid and
          paths[0].name == late_uuid + ".json",
          "late report event must use the application UUID filename/field: {}".format(
              entry))
    check(fixture.server.request_count(old_package) == 1,
          "original report must be delivered exactly once")
    check(fixture.server.request_count(late_package) == 0,
          "late report must wait for the restored timer, not be sent in the old POST")
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block restart appstore.timer",
    ], "late pending must restart the timer after the tick stop: {}".format(read_lines(log)))

    # A restarted timer tick delivers the preserved late event once and stops.
    result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "late slow follow-up tick failed: " + result.output)
    check(not case.pending_path().exists(), "follow-up tick must keep pending settled")
    check(case.record_paths() == [], "late follow-up tick must drain the queue")
    validate_reports_for_package(fixture, old_package)
    validate_reports_for_package(fixture, late_package, late_uuid)
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block restart appstore.timer",
        "--user --no-block stop appstore.timer",
    ], "late follow-up tick must stop only when the queue is truly empty: {}".format(
        read_lines(log)))


def test_tick_late_handoff_at_stop_boundary(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-late-stop")
    package = "late-stop-package"
    tx = "tx-late-stop"
    case.set_dpkg({package: "1.0.0"})
    source = late_pending_source(
        case, "late-stop",
        pending_payload(case, tx, package=package, expected="1.0.0"))
    fake, log, tenv = make_fake_systemctl(
        case, stop_body=copy_pending_on_stop_body(case, source))
    result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "stop-boundary late-pending tick failed: " + result.output)
    check(not case.pending_path().exists(),
          "stop-boundary late pending must be settled by the post-tick check")
    installed = case.installed()
    boundary_uuid = E2E.app_uuid_for_package(package)
    check(installed.get(boundary_uuid, {}).get("package") == package and
          installed.get(boundary_uuid, {}).get("version") == "1.0.0",
          "stop-boundary late install must be recorded: {}".format(installed))
    paths = case.record_paths()
    boundary_entry = read_record(paths[0]) if len(paths) == 1 else {}
    check(len(paths) == 1 and boundary_entry.get("package") == package and
          paths[0].name == boundary_uuid + ".json" and
          boundary_entry.get("uuid") == boundary_uuid,
          "stop-boundary late install must enqueue one preserved event")
    check(fixture.server.request_count() == 0,
          "stop-boundary late event must be delivered by the restarted timer")
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block restart appstore.timer",
    ], "stop-boundary late pending must not leave the timer stopped: {}".format(
        read_lines(log)))

    result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "stop-boundary late follow-up tick failed: " + result.output)
    check(case.pending_path().exists() is False and case.record_paths() == [],
          "stop-boundary follow-up tick must settle and drain")
    validate_reports_for_package(fixture, package, boundary_uuid)
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block restart appstore.timer",
        "--user --no-block stop appstore.timer",
    ], "stop-boundary follow-up tick must stop once when empty: {}".format(
        read_lines(log)))


def test_tick_late_handoff_lock_busy_restores_timer(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-late-stop-lock-busy")
    package = "late-busy-package"
    tx = "tx-late-busy"
    case.set_dpkg({package: "1.0.0"})
    source = late_pending_source(
        case, "late-busy",
        pending_payload(case, tx, package=package, expected="1.0.0"))
    original = source.read_bytes()
    fake, log, tenv = make_fake_systemctl(
        case, stop_body=copy_pending_on_stop_body(case, source))
    lock_fd = os.open(str(case.state / "package-transaction.lock"),
                      os.O_CREAT | os.O_RDWR, 0o644)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "lock-busy stop-boundary tick failed: " + result.output)
    check(case.pending_path().read_bytes() == original,
          "lock-busy late pending must stay unchanged for retry")
    check(case.record_paths() == [],
          "lock-busy late pending must not enqueue before verification")
    check(fixture.server.request_count() == 0,
          "lock-busy late pending must not send before finalization")
    check(not (case.state / "installed.json").exists(),
          "lock-busy late pending must not partially write installed state")
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block start appstore.timer",
    ], "verified pending stuck on transaction lock must restore the stopped timer: {}".format(
        read_lines(log)))

    result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0, "lock-busy late recovery tick failed: " + result.output)
    check(not case.pending_path().exists(), "recovery must settle late pending")
    check(case.record_paths() == [], "recovery must drain late report")
    lock_busy_uuid = E2E.app_uuid_for_package(package)
    validate_reports_for_package(fixture, package, lock_busy_uuid)
    check(read_lines(log) == [
        "--user --no-block stop appstore.timer",
        "--user --no-block start appstore.timer",
        "--user --no-block stop appstore.timer",
    ], "lock-busy recovery must stop only after delivery: {}".format(read_lines(log)))


def test_tick_late_handoff_state_write_failure_recovery(fixture):
    for fault_name in ("installed.json", "completed-package.json"):
        reset_server(fixture, 200)
        fault_tag = fault_name.replace(".", "-")
        case = fixture.case("handoff-late-write-fault-" + fault_tag)
        package = "late-write-package-" + fault_tag
        tx = "tx-late-write-" + fault_tag
        case.set_dpkg({package: "1.0.0"})
        fault_path = case.state / fault_name
        fault_path.mkdir(parents=True, exist_ok=True)
        source = late_pending_source(
            case, "late-write-" + fault_tag,
            pending_payload(case, tx, package=package, expected="1.0.0"))
        original = source.read_bytes()
        fake, log, tenv = make_fake_systemctl(
            case, label="systemctl-" + fault_tag,
            stop_body=copy_pending_on_stop_body(case, source))
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0,
              fault_name + " late-write tick failed: " + result.output)
        check(case.pending_path().read_bytes() == original,
              fault_name + " write failure must preserve late pending for retry")
        check(case.record_paths() == [],
              fault_name + " write failure must not enqueue a report event")
        check(fixture.server.request_count() == 0,
              fault_name + " write failure must not send a report")
        check(read_lines(log) == [
            "--user --no-block stop appstore.timer",
            "--user --no-block start appstore.timer",
        ], fault_name + " write failure must restore stopped timer: {}".format(
            read_lines(log)))

        # Keep the fault active across another tick: the persistent tick-entry
        # Retry must not stop/start the timer again (which would reset the 1s
        # activation every cycle), while an independent due record still gets
        # delivered normally in that tick.
        other_package = "late-write-other-" + fault_tag
        write_record_atomic(
            case.queue_dir() / ("other-" + fault_tag + ".json"),
            queue_entry("other-" + fault_tag, other_package, fixture.server.url()))
        log_before = read_lines(log)
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0,
              fault_name + " persistent-write-fault tick failed: " + result.output)
        check(case.pending_path().read_bytes() == original,
              fault_name + " persistent write failure must preserve pending for retry")
        check(fixture.server.request_count(other_package) == 1,
              fault_name + " persistent write failure must still deliver the independent due record")
        validate_reports_for_package(fixture, other_package)
        check(case.record_paths() == [],
              fault_name + " persistent write failure must not enqueue or keep the independent record")
        check(fixture.server.request_count(package) == 0,
              fault_name + " persistent write failure must not send the late report")
        check(read_lines(log) == log_before == [
            "--user --no-block stop appstore.timer",
            "--user --no-block start appstore.timer",
        ], fault_name + " persistent write failure must not add stop/start/reset: {}".format(
            read_lines(log)))

        fault_path.rmdir()
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0,
              fault_name + " write recovery tick failed: " + result.output)
        check(not case.pending_path().exists(),
              fault_name + " recovery must settle late pending")
        check(case.record_paths() == [],
              fault_name + " recovery must drain the late report")
        write_recovery_uuid = E2E.app_uuid_for_package(package)
        validate_reports_for_package(fixture, package, write_recovery_uuid)
        check(fixture.server.request_count(other_package) == 1,
              fault_name + " recovery must not resend the independent record")
        installed = case.installed()
        check(installed.get(write_recovery_uuid, {}).get("package") == package,
              fault_name + " recovery must persist one installed record: {}".format(
                  installed))
        check(read_lines(log) == [
            "--user --no-block stop appstore.timer",
            "--user --no-block start appstore.timer",
            "--user --no-block stop appstore.timer",
        ], fault_name + " recovery must stop once after delivery: {}".format(
            read_lines(log)))


def test_tick_late_negative_pending_no_wake(fixture):
    package = "late-negative-package"
    tx = "tx-late-negative"
    labels = ("wrong-version", "unknown-dpkg", "failed", "cancelled",
              "uninstall", "rollback", "malformed")
    for label in labels:
        reset_server(fixture, 200)
        case = fixture.case("handoff-late-negative-" + label)
        extra = {}
        action = "install"
        previous_installed = False
        previous_version = ""
        if label == "wrong-version":
            case.set_dpkg({package: "1.1.0"})
        elif label == "unknown-dpkg":
            case.set_dpkg_raw({package: {"version": "1.2.0", "query_error": True}})
        elif label == "failed":
            case.set_dpkg({package: "1.2.0"})
            extra = {"helper_failed": True, "helper_exit_code": 1}
        elif label == "cancelled":
            case.set_dpkg({package: "1.2.0"})
            (case.state / "package-cancel").write_text(tx + "\n", encoding="utf-8")
        elif label == "uninstall":
            case.set_dpkg({})
            action = "uninstall"
            previous_installed = True
            previous_version = "1.2.0"
        elif label == "rollback":
            case.set_dpkg({})
            extra = {"repair_requested": True, "repair_completed": True,
                     "repair_outcome": "rolled_back"}
        source = None
        if label == "malformed":
            source = late_pending_source(case, "late-neg-" + label, "{broken json\n")
        else:
            source = late_pending_source(
                case, "late-neg-" + label,
                pending_payload(
                    case, tx, action=action, package=package, expected="1.2.0",
                    previous_installed=previous_installed,
                    previous_version=previous_version, extra=extra))
        original = source.read_bytes()
        fake, log, tenv = make_fake_systemctl(
            case, label="systemctl-neg-" + label,
            stop_body=copy_pending_on_stop_body(case, source))
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
        ALL_OUTPUT.append(result.output)
        check(result.rc == 0,
              label + " late-negative tick failed: " + result.output)
        check(case.pending_path().read_bytes() == original,
              label + " late negative pending must stay untouched")
        check(case.record_paths() == [],
              label + " late negative pending must not enqueue a report")
        check(fixture.server.request_count() == 0,
              label + " late negative pending must not send a report")
        check(not (case.state / "installed.json").exists(),
              label + " late negative pending must not write installed state")
        check(read_lines(log) == ["--user --no-block stop appstore.timer"],
              label + " late negative pending must not wake the timer again: {}".format(
                  read_lines(log)))


def test_tick_late_negative_during_slow_post(fixture):
    reset_server(fixture, 200)
    case = fixture.case("handoff-late-negative-slow-post")
    old_package = "late-neg-slow-old-package"
    late_package = "late-neg-slow-new-package"
    tx = "tx-late-neg-slow"
    case.set_dpkg({old_package: "1.0.0", late_package: "1.1.0"})
    endpoint = fixture.server.url()
    write_record_atomic(
        case.queue_dir() / "late-neg-slow-old-id.json",
        queue_entry("late-neg-slow-old-id", old_package, endpoint))
    late_json = json.dumps(
        pending_payload(case, tx, package=late_package, expected="1.2.0"),
        indent=2) + "\n"
    late_written = threading.Event()

    def during_slow_post(record):
        if late_written.is_set():
            return
        parsed = json.loads(record["body"].decode("utf-8"))
        check(parsed.get("package") == old_package,
              "slow POST hook must run for the original report")
        case.pending_path().write_text(late_json, encoding="utf-8")
        os.chmod(case.pending_path(), 0o600)
        late_written.set()

    fixture.server.delay = 0.45
    fixture.server.before_response = during_slow_post
    fake, log, tenv = make_fake_systemctl(case)
    try:
        result = case.run(["--install-report-tick"], extra_env=tenv, timeout=15)
    finally:
        fixture.server.before_response = None
        fixture.server.delay = 0.0
    ALL_OUTPUT.append(result.output)
    check(result.rc == 0,
          "slow POST late-negative tick failed: " + result.output)
    check(late_written.is_set(),
          "wrong-version late pending must arrive during the slow POST")
    check(case.pending_path().read_text(encoding="utf-8") == late_json,
          "wrong-version late pending must stay untouched")
    check(case.record_paths() == [],
          "wrong-version late pending must not enqueue a report")
    check(fixture.server.request_count(old_package) == 1 and
          fixture.server.request_count(late_package) == 0,
          "only the original report may be sent")
    validate_reports_for_package(fixture, old_package)
    check(not (case.state / "installed.json").exists(),
          "wrong-version late pending must not write installed state")
    check(read_lines(log) == ["--user --no-block stop appstore.timer"],
          "wrong-version late pending must not restart the timer: {}".format(
              read_lines(log)))


PROBE_SOURCE = r'''
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

namespace appstore {
bool run_backend_process_mode(int argc, char **argv, int *exit_code);
int native_backend_main(int argc, char **argv);
}

namespace {
char g_log_path[4096];
char g_exec_mode[32] = "ok";
long g_exec_delay_ms = 0;
uid_t g_uid = 0;
uid_t g_euid = 0;
gid_t g_gid = 1000;
gid_t g_egid = 1000;
uid_t g_passwd_uid = 1000;
char g_passwd_name[256] = "devuser";
char g_passwd_dir[4096] = "/tmp";
struct passwd g_passwd {};

void append_log_line(const char *kind, const char *a, const char *b)
{
    if (!g_log_path[0]) return;
    char buffer[12288];
    const int length = snprintf(buffer, sizeof(buffer), "%s\t%d\t%s\t%s\n",
                                kind, static_cast<int>(getpid()), a ? a : "", b ? b : "");
    if (length <= 0) return;
    const int fd = ::open(g_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    (void)::write(fd, buffer, static_cast<size_t>(length));
    ::close(fd);
}

void copy_env(char *destination, size_t size, const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    if (!value) value = fallback;
    if (!value) value = "";
    std::snprintf(destination, size, "%s", value);
}

void load_probe_config()
{
    copy_env(g_log_path, sizeof(g_log_path), "HANDOFF_PROBE_EXEC_LOG", "");
    copy_env(g_exec_mode, sizeof(g_exec_mode), "HANDOFF_PROBE_EXEC_MODE", "ok");
    const char *delay = std::getenv("HANDOFF_PROBE_EXEC_DELAY_MS");
    g_exec_delay_ms = delay ? std::strtol(delay, nullptr, 10) : 0;
    const char *euid = std::getenv("HANDOFF_PROBE_EUID");
    const int initial = euid ? std::atoi(euid) : 0;
    g_uid = static_cast<uid_t>(initial);
    g_euid = static_cast<uid_t>(initial);
    g_gid = static_cast<gid_t>(initial);
    g_egid = static_cast<gid_t>(initial);
    const char *passwd_uid = std::getenv("HANDOFF_PROBE_PASSWD_UID");
    g_passwd_uid = passwd_uid ? static_cast<uid_t>(std::atoi(passwd_uid)) : 1000;
    copy_env(g_passwd_name, sizeof(g_passwd_name), "HANDOFF_PROBE_PASSWD_NAME", "devuser");
    copy_env(g_passwd_dir, sizeof(g_passwd_dir), "HANDOFF_PROBE_PASSWD_HOME", "/tmp");
    std::memset(&g_passwd, 0, sizeof(g_passwd));
    g_passwd.pw_name = g_passwd_name;
    g_passwd.pw_passwd = const_cast<char *>("x");
    g_passwd.pw_uid = g_passwd_uid;
    g_passwd.pw_gid = g_passwd_uid;
    g_passwd.pw_gecos = const_cast<char *>("");
    g_passwd.pw_dir = g_passwd_dir;
    g_passwd.pw_shell = const_cast<char *>("/bin/sh");
}
}

extern "C" {
uid_t __wrap_getuid(void) { return g_uid; }
uid_t __wrap_geteuid(void) { return g_euid; }
gid_t __wrap_getgid(void) { return g_gid; }
gid_t __wrap_getegid(void) { return g_egid; }
struct passwd *__wrap_getpwuid(uid_t uid)
{
    return uid == g_passwd_uid ? &g_passwd : nullptr;
}
int __wrap_setgroups(size_t size, const gid_t *list)
{
    (void)list;
    char value[64];
    std::snprintf(value, sizeof(value), "%zu", size);
    append_log_line("DROP", "setgroups", value);
    return 0;
}
int __wrap_setresgid(gid_t real_gid, gid_t effective_gid, gid_t saved_gid)
{
    char value[128];
    std::snprintf(value, sizeof(value), "%u,%u,%u",
                  static_cast<unsigned>(real_gid),
                  static_cast<unsigned>(effective_gid),
                  static_cast<unsigned>(saved_gid));
    append_log_line("DROP", "setresgid", value);
    g_gid = real_gid;
    g_egid = effective_gid;
    return 0;
}
int __wrap_setresuid(uid_t real_uid, uid_t effective_uid, uid_t saved_uid)
{
    char value[128];
    std::snprintf(value, sizeof(value), "%u,%u,%u",
                  static_cast<unsigned>(real_uid),
                  static_cast<unsigned>(effective_uid),
                  static_cast<unsigned>(saved_uid));
    append_log_line("DROP", "setresuid", value);
    g_uid = real_uid;
    g_euid = effective_uid;
    return 0;
}
int __wrap_execve(const char *path, char *const argv[], char *const envp[])
{
    append_log_line("EXEC_PATH", path ? path : "(null)", "");
    if (argv) {
        for (int index = 0; argv[index]; ++index) {
            char position[32];
            std::snprintf(position, sizeof(position), "%d", index);
            append_log_line("ARG", position, argv[index]);
        }
    }
    if (envp) {
        for (int index = 0; envp[index]; ++index) {
            char position[32];
            std::snprintf(position, sizeof(position), "%d", index);
            append_log_line("ENV", position, envp[index]);
        }
    }
    if (std::strcmp(g_exec_mode, "delay") == 0 && g_exec_delay_ms > 0) {
        struct timespec duration {};
        duration.tv_sec = g_exec_delay_ms / 1000;
        duration.tv_nsec = (g_exec_delay_ms % 1000) * 1000000L;
        nanosleep(&duration, nullptr);
        append_log_line("AFTER_DELAY", "exec", "");
        ::_exit(0);
    }
    if (std::strcmp(g_exec_mode, "fail") == 0) {
        errno = ENOENT;
        return -1;
    }
    ::_exit(0);
}
}

int main(int argc, char **argv)
{
    load_probe_config();
    int code = 0;
    if (appstore::run_backend_process_mode(argc, argv, &code)) return code;
    return appstore::native_backend_main(argc, argv);
}
'''


def compile_probe(work_root):
    cxx = os.environ.get("CXX", "g++")
    if not shutil.which(cxx):
        raise AssertionError("C++ compiler not found for handoff probe: " + cxx)
    probe_dir = work_root / "probe-build"
    probe_dir.mkdir(parents=True, exist_ok=True)
    source = probe_dir / "probe_main.cpp"
    source.write_text(PROBE_SOURCE, encoding="utf-8")
    probe = probe_dir / "appstore-handoff-probe"
    ext_components = Path(os.environ.get(
        "CARDPUTERZERO_EXT_COMPONENTS_PATH",
        str(PROJECT_DIR.parent.parent / "ext_components")))
    sdk_root = Path(os.environ.get(
        "CARDPUTERZERO_SDK_PATH",
        str(PROJECT_DIR.parent.parent / "SDK")))
    command = [
        cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-pthread",
        "-I" + str(PROJECT_DIR / "main" / "backend"),
        "-I" + str(PROJECT_DIR / "main" / "interface"),
        "-I" + str(PROJECT_DIR / "main" / "include"),
        "-I" + str(PROJECT_DIR / "main" / "ui"),
        "-I" + str(ext_components / "cp0_lvgl" / "include"),
        "-I" + str(sdk_root / "github_source" / "eventpp" / "include"),
        "-isystem", str(sdk_root / "components" / "utilities" / "include"),
        str(source),
        str(PROJECT_DIR / "main" / "backend" / "appstore_native.cpp"),
        str(PROJECT_DIR / "main" / "backend" / "appstore_install_report.cpp"),
        str(PROJECT_DIR / "main" / "backend" / "appstore_curl_multi.cpp"),
        "-Wl,--wrap=getuid",
        "-Wl,--wrap=geteuid",
        "-Wl,--wrap=getgid",
        "-Wl,--wrap=getegid",
        "-Wl,--wrap=getpwuid",
        "-Wl,--wrap=setgroups",
        "-Wl,--wrap=setresgid",
        "-Wl,--wrap=setresuid",
        "-Wl,--wrap=execve",
        "-lcrypto",
        "-o", str(probe),
    ]
    process = subprocess.run(
        command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
    log_path = probe_dir / "compile.log"
    log_path.write_text(" ".join(shlex.quote(item) for item in command) + "\n" +
                        process.stdout, encoding="utf-8")
    check(process.returncode == 0,
          "handoff probe compile failed; see {}:\n{}".format(log_path, process.stdout))
    return probe, log_path


def write_probe_tools(bin_dir):
    bin_dir.mkdir(parents=True, exist_ok=True)
    scripts = {
        "dpkg-deb": """#!/bin/sh
set -eu
case "$3" in
    Package) printf '%s\\n' "${PROBE_DEB_PACKAGE:-demo-package}" ;;
    Version) printf '%s\\n' "${PROBE_DEB_VERSION:-1.2.0}" ;;
    Pre-Depends|Depends) : ;;
    *) exit 1 ;;
esac
""",
        "dpkg-query": """#!/bin/sh
set -eu
if [ "$1" = "-L" ]; then
    printf '/usr/bin/demo-package\\n'
    exit 0
fi
if [ -f "$PROBE_PACKAGE_STATE" ]; then
    printf 'ii \\t%s\\n' "$(cat "$PROBE_PACKAGE_STATE")"
    exit 0
fi
printf 'dpkg-query: no packages found matching demo-package\\n' >&2
exit 1
""",
        "dpkg": """#!/bin/sh
set -eu
printf '%s\\n' "$*" >> "$PROBE_DPKG_LOG"
case "$1" in
    --triggers-only) exit 0 ;;
esac
if [ "${PROBE_DPKG_FAIL:-0}" = 1 ]; then
    exit 1
fi
case "$1" in
    --install)
        printf '%s\\n' "${PROBE_DPKG_RESULT_VERSION:-${PROBE_EXPECTED_VERSION:-1.2.0}}" > "$PROBE_PACKAGE_STATE"
        exit 0
        ;;
    --remove)
        rm -f "$PROBE_PACKAGE_STATE"
        exit 0
        ;;
esac
exit 2
""",
    }
    for name, content in scripts.items():
        path = bin_dir / name
        path.write_text(content, encoding="utf-8")
        os.chmod(path, 0o755)


def probe_pending_json(tx, deb, md5, action="install", package="demo-package",
                       expected="1.2.0", previous_installed=False, previous_version="",
                       helper_completed=False, extra=None):
    pending = {
        "schema_version": 2,
        "transaction_id": tx,
        "action": action,
        "app_id": E2E.APP_UUID_DEMO,
        "package": package,
        "created_at": "2026-01-01T00:00:00+0000",
        "helper_completed": helper_completed,
        "previously_installed": previous_installed,
        "previous_version": previous_version,
        "expected_version": expected,
        "expected_package_version": expected,
        "deb_path": str(deb),
        "expected_md5": md5,
        "app_snapshot": {
            "uuid": E2E.APP_UUID_DEMO,
            "share_code": "demo",
            "title": "Demo",
            "version": expected,
            "download": {
                "type": "deb",
                "package": package,
                "url": "https://example.invalid/demo.deb",
                "md5": "0" * 32,
            },
            "app": {"applaunch": {"exec": "/usr/bin/demo-package"}},
        },
    }
    if action == "uninstall":
        pending.pop("expected_package_version", None)
    if extra:
        pending.update(extra)
    return pending


class ProbeHarness:
    def __init__(self, probe, work_root):
        self.probe = probe
        self.work_root = work_root
        self.bin_dir = work_root / "probe-bin"
        write_probe_tools(self.bin_dir)
        self.counter = 0

    def run(self, label, pending, helper_action="install", value=None,
            sudo_uid="1000", sudo_user="devuser", extra_env=None,
            state_override=None, passwd_home=None, dpkg_fail=False,
            dpkg_result_version=None, exec_mode=None, exec_delay_ms=0,
            common_env_exclude=None, initial_package_state=None,
            preserve_checksums=False):
        self.counter += 1
        root = self.work_root / "probe-cases" / "{}-{}".format(label, self.counter)
        home = root / "home"
        state = root / "state"
        home.mkdir(parents=True, exist_ok=True)
        state.mkdir(parents=True, exist_ok=True)
        deb = root / "demo.deb"
        deb.write_bytes(b"fake deb payload\n")
        md5 = hashlib.md5(deb.read_bytes()).hexdigest()
        if isinstance(pending, dict):
            pending = json.loads(json.dumps(pending))
            if not preserve_checksums and "expected_md5" in pending:
                pending["expected_md5"] = md5
            if "deb_path" in pending:
                pending["deb_path"] = str(deb)
        if state_override is None:
            pending_path = home / ".local/share/cardputerzero-appstore/pending-package.json"
        else:
            state_override.mkdir(parents=True, exist_ok=True)
            pending_path = state_override / "pending-package.json"
        pending_path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(pending, str):
            pending_path.write_text(pending, encoding="utf-8")
        else:
            pending_path.write_text(json.dumps(pending, indent=2) + "\n", encoding="utf-8")
        exec_log = root / "exec.log"
        package_state = root / "package-state"
        dpkg_log = root / "dpkg.log"
        if initial_package_state is not None:
            package_state.write_text(str(initial_package_state) + "\n", encoding="utf-8")
        env = {
            "PATH": str(self.bin_dir) + ":/usr/bin:/bin",
            "HOME": str(home),
            "HANDOFF_PROBE_EXEC_LOG": str(exec_log),
            "HANDOFF_PROBE_PASSWD_HOME": str(passwd_home or home),
            "HANDOFF_PROBE_PASSWD_NAME": "devuser",
            "HANDOFF_PROBE_PASSWD_UID": "1000",
            "HANDOFF_PROBE_EUID": "0",
            "PROBE_PACKAGE_STATE": str(package_state),
            "PROBE_DPKG_LOG": str(dpkg_log),
            "PROBE_EXPECTED_VERSION": "1.2.0",
        }
        if sudo_uid is not None:
            env["SUDO_UID"] = sudo_uid
        if sudo_user is not None:
            env["SUDO_USER"] = sudo_user
        if state_override is not None:
            env["M5APPSTORE_STATE_DIR"] = str(state_override)
        if passwd_home is not None:
            env["HANDOFF_PROBE_PASSWD_HOME"] = str(passwd_home)
        if dpkg_fail:
            env["PROBE_DPKG_FAIL"] = "1"
        if dpkg_result_version is not None:
            env["PROBE_DPKG_RESULT_VERSION"] = dpkg_result_version
        if exec_mode is not None:
            env["HANDOFF_PROBE_EXEC_MODE"] = exec_mode
        if exec_delay_ms:
            env["HANDOFF_PROBE_EXEC_DELAY_MS"] = str(exec_delay_ms)
        if extra_env:
            env.update(extra_env)
        if common_env_exclude:
            for key in common_env_exclude:
                env.pop(key, None)
        if value is None:
            value = str(deb) if helper_action == "install" else "demo-package"
        arguments = [
            str(self.probe), "--package-helper", helper_action,
            "--package-value", value,
            "--package-transaction", pending["transaction_id"] if isinstance(pending, dict) else "",
            "--package-pending-path", str(pending_path),
        ]
        if isinstance(pending, dict) and pending.get("action") == "reinstall":
            arguments.append("--package-reinstall")
        started = time.monotonic()
        process = subprocess.run(
            arguments, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20)
        elapsed = time.monotonic() - started
        output = (process.stdout + process.stderr).decode("utf-8", "replace")
        ALL_OUTPUT.append(output)
        context = {
            "root": root, "home": home, "state": state, "pending_path": pending_path,
            "exec_log": exec_log, "package_state": package_state, "dpkg_log": dpkg_log,
            "process": process, "output": output, "elapsed": elapsed,
            "pending": pending,
        }
        return context


def parse_probe_log(path):
    path = Path(path)
    if not path.exists():
        return []
    entries = []
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split("\t", 3)
        entries.append(parts)
    return entries


def check_probe_success_notification(context):
    pending_path = context["pending_path"]
    pending = json.loads(pending_path.read_text(encoding="utf-8"))
    check(pending.get("helper_completed") is True,
          "helper must persist helper_completed=true: {}".format(pending))
    entries = parse_probe_log(context["exec_log"])
    drops = [entry for entry in entries if entry and entry[0] == "DROP"]
    check([entry[2] for entry in drops] == ["setgroups", "setresgid", "setresuid"],
          "notification child must drop supplementary groups/gid/uid before exec: {}".format(drops))
    check(all(entry[3] == "1000,1000,1000" for entry in drops[1:]),
          "privilege drop must target UID/GID 1000: {}".format(drops))
    exec_paths = [entry for entry in entries if entry and entry[0] == "EXEC_PATH"]
    check(len(exec_paths) == 1 and exec_paths[0][2] == "/usr/bin/systemctl",
          "notification must exec fixed absolute /usr/bin/systemctl: {}".format(entries))
    args = [entry[3] for entry in entries if entry and entry[0] == "ARG"]
    check(args == ["/usr/bin/systemctl", "--user", "--no-block", "restart", "appstore.timer"],
          "notification argv must be fixed: {}".format(args))
    envs = [entry[3] for entry in entries if entry and entry[0] == "ENV"]
    expected_envs = [
        "HOME=" + str(context["home"]),
        "USER=devuser",
        "LOGNAME=devuser",
        "XDG_RUNTIME_DIR=/run/user/1000",
        "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus",
    ]
    check(sorted(envs) == sorted(expected_envs),
          "notification environment must be clean/fixed: {}".format(envs))
    for value in envs:
        check(not value.startswith("M5APPSTORE_"), "test/config env leaked to timer: " + value)
        check(not value.startswith("SUDO_"), "sudo env leaked to timer: " + value)
        check(not value.startswith("PATH="), "PATH must not be passed: " + value)
    first_drop_index = min(index for index, entry in enumerate(entries) if entry[0] == "DROP")
    exec_index = min(index for index, entry in enumerate(entries) if entry[0] == "EXEC_PATH")
    check(first_drop_index < exec_index, "privilege drop must precede exec")
    state_dir = pending_path.parent
    check(not (state_dir / "install-reports.d").exists(),
          "root helper must not create/write the user report queue")
    check(not (state_dir / "install-reports.json").exists(),
          "root helper must not write aggregate report queue")


def test_helper_notification_probe(probe, work_root):
    harness = ProbeHarness(probe, work_root)

    def base_pending(tx="tx-helper-success", **overrides):
        deb = work_root / "placeholder.deb"
        md5 = hashlib.md5(b"fake deb payload\n").hexdigest()
        kwargs = {}
        kwargs.update(overrides)
        return probe_pending_json(tx, deb, md5, **kwargs)

    # Success install with simulated root/SUDO_UID/getpwuid wakes the fixed
    # user timer command once after persisting helper_completed.
    context = harness.run("success", base_pending())
    check(context["process"].returncode == 0,
          "success helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "success helper output missing PACKAGE_HELPER: " + context["output"])
    check_probe_success_notification(context)

    sha256 = hashlib.sha256(b"fake deb payload\n").hexdigest()

    def sha256_pending(tx, expected=None):
        pending = probe_pending_json(tx, work_root / "placeholder.deb", "0" * 32)
        pending.pop("expected_md5")
        pending["expected_sha256"] = expected or sha256
        return pending

    context = harness.run("sha256-success", sha256_pending("tx-sha256-success"))
    check(context["process"].returncode == 0,
          "sha256-success helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "sha256-success helper output missing PACKAGE_HELPER: " + context["output"])
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(pending.get("helper_completed") is True,
          "sha256-success helper must persist helper_completed")

    context = harness.run("sha256-mismatch",
                          base_pending("tx-sha256-mismatch", extra={"expected_sha256": "0" * 64}))
    check(context["process"].returncode != 0,
          "mismatched SHA-256 must fail even when MD5 matches")
    check("SHA-256 verification" in context["output"],
          "mismatched SHA-256 error missing: " + context["output"])
    check(not Path(context["dpkg_log"]).exists(),
          "mismatched SHA-256 must not run the package manager")
    if Path(context["pending_path"]).exists():
        pending = json.loads(Path(context["pending_path"]).read_text(encoding="utf-8"))
        check(not pending.get("helper_completed", False),
              "mismatched SHA-256 must not persist helper_completed")

    missing = probe_pending_json("tx-missing-checksum", work_root / "placeholder.deb", "0" * 32)
    missing.pop("expected_md5")
    context = harness.run("missing-checksum", missing)
    check(context["process"].returncode != 0, "missing checksum must fail helper")
    check("checksum is missing" in context["output"],
          "missing checksum error missing: " + context["output"])

    invalid = probe_pending_json("tx-invalid-checksum", work_root / "placeholder.deb", "0" * 32)
    invalid["expected_sha256"] = "not-a-sha256"
    context = harness.run("invalid-checksum", invalid)
    check(context["process"].returncode != 0, "invalid checksum must fail helper")
    check("checksum is invalid" in context["output"],
          "invalid checksum error missing: " + context["output"])

    invalid_md5 = probe_pending_json("tx-invalid-md5", work_root / "placeholder.deb", "not-an-md5")
    context = harness.run("invalid-md5", invalid_md5, preserve_checksums=True)
    check(context["process"].returncode != 0, "invalid MD5 must fail helper")
    check("checksum is invalid" in context["output"],
          "invalid MD5 error missing: " + context["output"])

    upper_sha256 = sha256.upper()
    context = harness.run("sha256-uppercase", sha256_pending("tx-sha256-uppercase", upper_sha256))
    check(context["process"].returncode == 0,
          "uppercase SHA-256 helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "uppercase SHA-256 helper output missing PACKAGE_HELPER: " + context["output"])

    upper_md5 = hashlib.md5(b"fake deb payload\n").hexdigest().upper()
    upper_md5_pending = probe_pending_json("tx-md5-uppercase", work_root / "placeholder.deb", upper_md5)
    context = harness.run("md5-uppercase", upper_md5_pending, preserve_checksums=True)
    check(context["process"].returncode == 0,
          "uppercase MD5 helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "uppercase MD5 helper output missing PACKAGE_HELPER: " + context["output"])

    def snapshot_pending(tx, snapshot_sha, keep_expected_md5):
        pending = probe_pending_json(tx, work_root / "placeholder.deb", "0" * 32)
        if not keep_expected_md5:
            pending.pop("expected_md5")
        pending["app_snapshot"]["download"]["sha256"] = snapshot_sha
        return pending

    context = harness.run("snapshot-sha256-success",
                          snapshot_pending("tx-snapshot-sha256-success", sha256, False))
    check(context["process"].returncode == 0,
          "snapshot SHA-256 helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "snapshot SHA-256 helper output missing PACKAGE_HELPER: " + context["output"])
    context = harness.run("snapshot-sha256-mismatch",
                          snapshot_pending("tx-snapshot-sha256-mismatch", "0" * 64, True))
    check(context["process"].returncode != 0,
          "snapshot SHA-256 mismatch must override matching expected_md5")
    check("SHA-256 verification" in context["output"],
          "snapshot SHA-256 mismatch error missing: " + context["output"])

    # Delayed child is bounded and reaped so install success is unaffected.
    context = harness.run("bounded", base_pending("tx-helper-bounded"),
                          exec_mode="delay", exec_delay_ms=5000)
    check(context["process"].returncode == 0,
          "bounded helper failed: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "bounded helper output missing PACKAGE_HELPER: " + context["output"])
    check(context["elapsed"] < 2.0,
          "notification wait must stay bounded (<2s), took {:.2f}s".format(context["elapsed"]))
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(pending.get("helper_completed") is True,
          "bounded helper must still persist helper_completed")
    entries = parse_probe_log(context["exec_log"])
    exec_entries = [entry for entry in entries if entry and entry[0] == "EXEC_PATH"]
    check(len(exec_entries) == 1, "bounded test must launch notification child once")
    child_pid = int(exec_entries[0][1])
    try:
        alive = True
        try:
            os.kill(child_pid, 0)
        except ProcessLookupError:
            alive = False
        except PermissionError:
            alive = False
        check(not alive, "timed-out notification child must be killed and reaped")
    finally:
        try:
            os.kill(child_pid, 9)
        except OSError:
            pass
    check(not any(entry and entry[0] == "AFTER_DELAY" for entry in entries),
          "delayed child must be killed before its delay expires")

    # Failed exec (no user manager/systemctl) must not affect helper success.
    context = harness.run("exec-fail", base_pending("tx-helper-exec-fail"),
                          exec_mode="fail")
    check(context["process"].returncode == 0,
          "exec failure must not affect helper success: " + context["output"])
    check("PACKAGE_HELPER\tinstall\t" in context["output"],
          "exec failure helper output missing PACKAGE_HELPER")
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(pending.get("helper_completed") is True,
          "exec failure must still persist helper_completed")

    def expect_no_notify(label, pending=None, **kwargs):
        helper_action = kwargs.pop("helper_action", "install")
        context = harness.run(label, pending or base_pending("tx-no-notify-" + label),
                              helper_action=helper_action, **kwargs)
        entries = parse_probe_log(context["exec_log"])
        check(not any(entry and entry[0] in ("EXEC_PATH", "DROP") for entry in entries),
              label + " must not notify user timer: {}".format(entries))
        return context

    # Trusted identity and fixed default path/config requirements.
    context = expect_no_notify("no-sudo-uid", sudo_uid=None)
    check(context["process"].returncode == 0 and "PACKAGE_HELPER" in context["output"],
          "no-sudo-uid helper should still complete: " + context["output"])
    context = expect_no_notify("wrong-sudo-uid", sudo_uid="1001")
    check(context["process"].returncode == 0, "wrong-sudo-uid helper failed: " + context["output"])
    context = expect_no_notify("wrong-sudo-user", sudo_user="otheruser")
    check(context["process"].returncode == 0, "wrong-sudo-user helper failed: " + context["output"])
    context = expect_no_notify("state-dir-override",
                               state_override=work_root / "override-state")
    check(context["process"].returncode == 0,
          "state-dir override helper failed: " + context["output"])
    context = expect_no_notify(
        "report-url-override",
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": "https://localhost:1/v1/installations"})
    check(context["process"].returncode == 0,
          "report-url override helper failed: " + context["output"])
    context = expect_no_notify(
        "report-url-empty", extra_env={"M5APPSTORE_INSTALL_REPORT_URL": ""})
    check(context["process"].returncode == 0,
          "empty report-url helper failed: " + context["output"])
    seam_log = work_root / "probe-seam-systemctl.log"
    seam_script = work_root / "probe-seam-systemctl"
    seam_script.write_text(
        "#!/bin/sh\nprintf '%s\\n' \"$*\" >> " + shlex.quote(str(seam_log)) + "\nexit 0\n",
        encoding="utf-8")
    os.chmod(seam_script, 0o755)
    context = expect_no_notify(
        "test-systemctl-override",
        extra_env={"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(seam_script)})
    check(context["process"].returncode == 0,
          "test-systemctl override helper failed: " + context["output"])
    check(not seam_log.exists(),
          "privileged path must never consult M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL")
    other_home = work_root / "other-passwd-home"
    other_home.mkdir(parents=True, exist_ok=True)
    context = expect_no_notify("passwd-path-mismatch", passwd_home=other_home)
    check(context["process"].returncode != 0,
          "pending path not matching getpwuid default must be rejected")
    # Existing helper path validation rejects non-default pending path too.
    nondefault_state = work_root / "nondefault-state"
    context = harness.run("nondefault-pending", base_pending("tx-nondefault"),
                          state_override=nondefault_state,
                          extra_env={"M5APPSTORE_STATE_DIR": ""})
    entries = parse_probe_log(context["exec_log"])
    check(not any(entry and entry[0] == "EXEC_PATH" for entry in entries),
          "non-default pending path must not notify")
    check(context["process"].returncode != 0,
          "explicit non-default pending path without state override must be rejected")

    # Uninstall, repair rollback, repair restore, failure and wrong version do
    # not notify and keep helper exit behavior.
    deb = work_root / "placeholder.deb"
    md5 = hashlib.md5(b"fake deb payload\n").hexdigest()
    uninstall = probe_pending_json("tx-uninstall", deb, md5, action="uninstall",
                                   previous_installed=True, previous_version="1.2.0")
    context = expect_no_notify("uninstall", pending=uninstall, helper_action="uninstall")
    check(context["process"].returncode == 0,
          "uninstall helper failed: " + context["output"])
    check("PACKAGE_HELPER\tuninstall\t" in context["output"],
          "uninstall helper output missing PACKAGE_HELPER")
    rollback = probe_pending_json(
        "tx-rollback", deb, md5, extra={"repair_requested": True})
    context = expect_no_notify("repair-rollback", pending=rollback, helper_action="repair")
    check(context["process"].returncode == 0,
          "repair rollback helper failed: " + context["output"])
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(pending.get("repair_outcome") == "rolled_back" and
          pending.get("helper_completed") is True,
          "rollback helper must persist rolled_back completion: {}".format(pending))
    restore = probe_pending_json(
        "tx-restore", deb, md5, action="upgrade", previous_installed=True,
        previous_version="1.1.0", extra={"repair_requested": True})
    context = expect_no_notify("repair-restore", pending=restore,
                               helper_action="repair",
                               initial_package_state="1.1.0")
    check(context["process"].returncode == 0,
          "repair restore helper failed: " + context["output"])
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(pending.get("repair_outcome") == "restored" and
          pending.get("helper_completed") is True,
          "restore helper must persist restored completion: {}".format(pending))
    entries = parse_probe_log(context["exec_log"])
    check(not any(entry and entry[0] == "EXEC_PATH" for entry in entries),
          "restored outcome must not notify: {}".format(entries))
    context = expect_no_notify("install-failure", dpkg_fail=True)
    check(context["process"].returncode != 0,
          "failed package manager must still fail helper")
    context = expect_no_notify("wrong-result-version", dpkg_result_version="1.1.0")
    check(context["process"].returncode != 0,
          "wrong resulting version must fail helper")
    pending = json.loads(context["pending_path"].read_text(encoding="utf-8"))
    check(not pending.get("helper_completed", False),
          "failed version verification must not persist helper_completed")


def main():
    argv = sys.argv[1:]
    runtime_only = False
    binary_arg = None
    for argument in argv:
        if argument == "--runtime-only":
            runtime_only = True
        elif argument.startswith("-"):
            print("unknown argument: " + argument, file=sys.stderr)
            print("usage: test_install_report_handoff.py <AppStore-binary> [--runtime-only]",
                  file=sys.stderr)
            return 2
        elif binary_arg is None:
            binary_arg = argument
        else:
            print("unexpected argument: " + argument, file=sys.stderr)
            print("usage: test_install_report_handoff.py <AppStore-binary> [--runtime-only]",
                  file=sys.stderr)
            return 2
    if binary_arg is None:
        print("usage: test_install_report_handoff.py <AppStore-binary> [--runtime-only]",
              file=sys.stderr)
        return 2
    if not shutil.which("openssl"):
        print("install report handoff tests skipped: openssl is required for test certificates")
        return 0
    binary = Path(binary_arg).resolve()
    work_tmp = os.environ.get("APPSTORE_HANDOFF_TMP", "")
    if work_tmp:
        work_root = Path(work_tmp)
        work_root.mkdir(parents=True, exist_ok=True)
        cleanup_work_root = False
    else:
        work_root = Path(tempfile.mkdtemp(prefix="appstore-handoff-"))
        cleanup_work_root = True
    if runtime_only:
        print("runtime-only mode: compiling/executing only runtime scenarios; "
              "probe compilation and helper notification probe skipped", flush=True)
    fixture = E2E.Fixture(str(binary))
    try:
        test_tick_success_actions(fixture)
        test_tick_negative_pending(fixture)
        test_tick_invalid_uuid_settles_without_report(fixture)
        test_tick_lock_busy_and_recovery(fixture)
        test_tick_concurrent_and_repeated(fixture)
        test_tick_queue_lock_busy_handoff(fixture)
        test_tick_empty_and_args(fixture)
        test_tick_late_handoff_after_slow_post(fixture)
        test_tick_late_handoff_at_stop_boundary(fixture)
        test_tick_late_handoff_lock_busy_restores_timer(fixture)
        test_tick_late_handoff_state_write_failure_recovery(fixture)
        test_tick_late_negative_pending_no_wake(fixture)
        test_tick_late_negative_during_slow_post(fixture)
        if not runtime_only:
            probe, probe_log = compile_probe(work_root)
            test_helper_notification_probe(probe, work_root)
    finally:
        fixture.close()
        if cleanup_work_root:
            shutil.rmtree(work_root, ignore_errors=True)
    if runtime_only:
        print("install report handoff runtime tests passed: {} checks "
              "(runtime-only; probe compilation and helper notification probe skipped)".format(
                  checks))
    else:
        print("install report handoff tests passed: {} checks (probe compile log: {})".format(
            checks, probe_log))
    return 0


if __name__ == "__main__":
    sys.exit(main())
