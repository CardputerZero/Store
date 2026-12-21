#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

"""End-to-end tests for successful-install reporting against a local HTTPS mock."""

import hashlib
import fcntl
import json
import math
import os
import select
import shutil
import socket
import ssl
import stat
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


SERIAL_A_CLEAN = "00001234abcdef01"
SERIAL_A_RAW = b" 00001234ABCDEF01 \r\n\x00"
HASH_A = "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3"
SERIAL_B_CLEAN = "00000000deadbeef"
SERIAL_B_RAW = b"00000000DEADBEEF"
HASH_B = "a7f08a439277fd327fe6a5f316604713416b49f79c98811cb5eb82ef103fffc0"
SERIAL_LEAKS = [
    SERIAL_A_CLEAN,
    SERIAL_A_CLEAN.upper(),
    SERIAL_B_CLEAN,
    SERIAL_B_CLEAN.upper(),
]

checks = 0
ALL_OUTPUT_BYTES = []


def check(condition, message):
    global checks
    checks += 1
    if not condition:
        raise AssertionError(message)


def wait_until(predicate, timeout=5.0, message="condition not reached"):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.02)
    raise AssertionError(message)


def write_bytes(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value), encoding="utf-8")
    temporary.replace(path)


def run_openssl(args):
    subprocess.run(
        ["openssl"] + args,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def make_certificates(directory):
    directory.mkdir(parents=True, exist_ok=True)
    ca_key = directory / "ca.key"
    ca_cert = directory / "ca.crt"
    server_key = directory / "server.key"
    server_csr = directory / "server.csr"
    server_cert = directory / "server.crt"
    extension_file = directory / "server-ext.cnf"
    extension_file.write_text(
        "[ext]\n"
        "subjectAltName=DNS:localhost\n"
        "basicConstraints=CA:FALSE\n"
        "keyUsage=digitalSignature,keyEncipherment\n"
        "extendedKeyUsage=serverAuth\n",
        encoding="utf-8",
    )
    run_openssl([
        "req", "-x509", "-newkey", "rsa:2048", "-nodes",
        "-keyout", str(ca_key), "-out", str(ca_cert), "-days", "2",
        "-subj", "/CN=AppStore Test CA",
        "-addext", "basicConstraints=critical,CA:TRUE",
        "-addext", "keyUsage=critical,keyCertSign,cRLSign",
    ])
    run_openssl([
        "req", "-newkey", "rsa:2048", "-nodes",
        "-keyout", str(server_key), "-out", str(server_csr),
        "-subj", "/CN=localhost",
    ])
    run_openssl([
        "x509", "-req", "-in", str(server_csr),
        "-CA", str(ca_cert), "-CAkey", str(ca_key), "-CAcreateserial",
        "-out", str(server_cert), "-days", "2",
        "-extfile", str(extension_file), "-extensions", "ext",
    ])
    return ca_cert, server_cert, server_key


class QuietHTTPSServer(ThreadingHTTPServer):
    daemon_threads = True
    block_on_close = False
    allow_reuse_address = True

    def handle_error(self, request, client_address):
        pass


class MockServer:
    def __init__(self, cert, key, port=0):
        self.lock = threading.Lock()
        self.requests = []
        self.unique_keys = set()
        self.status = 200
        self.delay = 0.0
        self.extra_headers = {}
        self.response_body = b""
        self.declared_body_length = None
        self.chunk_size = 0
        self.chunk_delay = 0.0
        self.before_response = None
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, format, *args):
                pass

            def _handle(self, method):
                self.close_connection = True
                length = int(self.headers.get("Content-Length", "0") or "0")
                body = self.rfile.read(length) if length > 0 else b""
                with outer.lock:
                    status_config = outer.status
                    delay_config = outer.delay
                    extra_headers = dict(outer.extra_headers)
                    response_config = outer.response_body
                    declared_body_length = outer.declared_body_length
                    chunk_size = outer.chunk_size
                    chunk_delay = outer.chunk_delay
                    before_response = outer.before_response
                status = (
                    status_config(method, self.path, body)
                    if callable(status_config)
                    else status_config
                )
                delay = (
                    delay_config(method, self.path, body)
                    if callable(delay_config)
                    else delay_config
                )
                parsed = None
                try:
                    parsed = json.loads(body.decode("utf-8"))
                except Exception:
                    parsed = None
                record = {
                    "method": method,
                    "path": self.path,
                    "headers": {key.lower(): value for key, value in self.headers.items()},
                    "header_items": list(self.headers.items()),
                    "body": body,
                    "response_status": status,
                    "response_bytes": 0,
                    "responded_at": None,
                    "responded_wall": None,
                    "received_at": time.monotonic(),
                    "received_wall": time.time(),
                }
                with outer.lock:
                    outer.requests.append(record)
                    if (
                        isinstance(parsed, dict)
                        and isinstance(parsed.get("device_hash"), str)
                        and isinstance(parsed.get("package"), str)
                        and 200 <= status < 300
                    ):
                        outer.unique_keys.add(
                            (parsed["device_hash"], parsed["package"])
                        )
                if delay:
                    time.sleep(delay)
                response_body = (
                    response_config(method, self.path, body)
                    if callable(response_config)
                    else response_config
                )
                if not isinstance(response_body, bytes):
                    response_body = b""
                if before_response is not None:
                    before_response(record)
                try:
                    self.send_response(status)
                    for name, value in extra_headers.items():
                        self.send_header(name, value)
                    if chunk_size > 0 and response_body:
                        self.send_header("Transfer-Encoding", "chunked")
                    else:
                        content_length = (
                            declared_body_length
                            if declared_body_length is not None
                            else len(response_body)
                        )
                        self.send_header("Content-Length", str(content_length))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    if chunk_size > 0 and response_body:
                        for offset in range(0, len(response_body), chunk_size):
                            chunk = response_body[offset:offset + chunk_size]
                            self.wfile.write(
                                ("{:x}\r\n".format(len(chunk))).encode("ascii")
                            )
                            self.wfile.write(chunk)
                            self.wfile.write(b"\r\n")
                            self.wfile.flush()
                            if chunk_delay:
                                time.sleep(chunk_delay)
                        self.wfile.write(b"0\r\n\r\n")
                        self.wfile.flush()
                    elif response_body:
                        self.wfile.write(response_body)
                        self.wfile.flush()
                except Exception:
                    pass
                with outer.lock:
                    record["response_bytes"] = len(response_body)
                    record["responded_at"] = time.monotonic()
                    record["responded_wall"] = time.time()

            def do_POST(self):
                self._handle("POST")

            def do_GET(self):
                self._handle("GET")

        self.httpd = QuietHTTPSServer(("127.0.0.1", port), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(str(cert), str(key))
        self.httpd.socket = context.wrap_socket(self.httpd.socket, server_side=True)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def url(self, host="localhost"):
        return "https://{}:{}/v1/installations".format(host, self.port)

    def reset_requests(self):
        with self.lock:
            self.requests.clear()
            self.response_body = b""
            self.declared_body_length = None
            self.chunk_size = 0
            self.chunk_delay = 0.0
            self.before_response = None

    def snapshot_requests(self):
        with self.lock:
            return [dict(record) for record in self.requests]

    def request_count(self, package=None):
        with self.lock:
            if package is None:
                return len(self.requests)
            count = 0
            for record in self.requests:
                try:
                    parsed = json.loads(record["body"].decode("utf-8"))
                except Exception:
                    continue
                if parsed.get("package") == package:
                    count += 1
            return count

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


class Result:
    def __init__(self, returncode, output, elapsed):
        self.rc = returncode
        self.output = output
        self.elapsed = elapsed


SCENARIO_LINES = []


def log_scenario(name, **fields):
    parts = ["SCENARIO", name]
    for key in sorted(fields):
        value = fields[key]
        if isinstance(value, (dict, list)):
            value = json.dumps(value, sort_keys=True, ensure_ascii=True,
                               separators=(",", ":"))
        parts.append("{}={}".format(key, value))
    line = " ".join(parts)
    SCENARIO_LINES.append(line)
    print(line, flush=True)


def request_log(records, start=None):
    if not records:
        return []
    origin = records[0]["received_at"] if start is None else start
    logged = []
    for record in records:
        responded = record.get("responded_at")
        logged.append({
            "status": record["response_status"],
            "bytes": record.get("response_bytes", 0),
            "t": round(record["received_at"] - origin, 3),
            "resp_t": (round(responded - origin, 3)
                       if responded is not None else None),
        })
    return logged


def queue_log(case):
    logged = []
    for entry in case.queue_entries():
        logged.append({
            "package": entry.get("package"),
            "attempts": entry.get("attempts"),
            "next_attempt_at": entry.get("next_attempt_at"),
        })
    return logged


class QueueLockFault:
    def __init__(self, path):
        self.path = Path(path)
        self.lock = threading.Lock()
        self.fd = None
        self.released = threading.Event()
        self.release_wall = None
        self.release_mono = None
        self.timer = None

    def acquire(self):
        with self.lock:
            if self.fd is not None:
                return
            self.path.parent.mkdir(parents=True, exist_ok=True)
            fd = os.open(str(self.path), os.O_CREAT | os.O_RDWR, 0o600)
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.fd = fd
            self.released.clear()

    def schedule_release(self, delay):
        self.timer = threading.Timer(delay, self.release)
        self.timer.daemon = True
        self.timer.start()

    def release(self):
        with self.lock:
            if self.fd is None:
                return
            # Record the release instant before unlocking so requests received
            # after this timestamp are provably after the fault window.
            self.release_wall = time.time()
            self.release_mono = time.monotonic()
            fcntl.flock(self.fd, fcntl.LOCK_UN)
            os.close(self.fd)
            self.fd = None
            self.released.set()


class ReadOnlyDirFault:
    def __init__(self, path):
        self.path = Path(path)
        self.lock = threading.Lock()
        self.saved_mode = None
        self.restore_wall = None
        self.restore_mono = None
        self.timer = None

    def make_readonly(self):
        with self.lock:
            if self.saved_mode is not None:
                return
            self.saved_mode = stat.S_IMODE(os.stat(self.path).st_mode)
            os.chmod(self.path, self.saved_mode & ~0o222)

    def schedule_restore(self, delay):
        self.timer = threading.Timer(delay, self.restore)
        self.timer.daemon = True
        self.timer.start()

    def restore(self):
        with self.lock:
            if self.saved_mode is None:
                return
            # Record the restore instant before chmod so requests received
            # after this timestamp are provably after the fault window.
            self.restore_wall = time.time()
            self.restore_mono = time.monotonic()
            os.chmod(self.path, self.saved_mode)
            self.saved_mode = None


def readonly_directory_fault_enforceable(path):
    path = Path(path)
    saved_mode = stat.S_IMODE(os.stat(path).st_mode)
    probe = path / ".readonly-probe-{}-{}".format(os.getpid(), time.monotonic_ns())
    try:
        os.chmod(path, saved_mode & ~0o222)
        try:
            fd = os.open(str(probe), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        except PermissionError:
            return True
        except OSError:
            return False
        else:
            os.close(fd)
            return False
    finally:
        try:
            probe.unlink()
        except OSError:
            pass
        os.chmod(path, saved_mode)


def unreadable_file_fault_enforceable(path):
    path = Path(path)
    saved_mode = stat.S_IMODE(os.stat(path).st_mode)
    try:
        os.chmod(path, 0o000)
        try:
            with open(path, "rb") as handle:
                handle.read(1)
        except PermissionError:
            return True
        return False
    finally:
        os.chmod(path, saved_mode)


def lock_file_available(path):
    path = Path(path)
    fd = os.open(str(path), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
        fcntl.flock(fd, fcntl.LOCK_UN)
        return True
    finally:
        os.close(fd)


STAGED_DIR_NAME = "install-reports.staged"
STAGED_ENTRY_KEYS = {
    "id",
    "device_hash",
    "package",
    "endpoint",
    "attempts",
    "next_attempt_at",
}


def staged_files(case):
    directory = case.state / STAGED_DIR_NAME
    if not directory.exists():
        return []
    return sorted(path for path in directory.iterdir() if path.is_file())


def staged_entries(case):
    entries = []
    for path in staged_files(case):
        if not path.name.endswith(".json"):
            continue
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except Exception as error:
            raise AssertionError(
                "invalid staged file {}: {}".format(path, error))
        if not isinstance(data, dict) or data.get("schema_version") != 1:
            raise AssertionError("bad staged schema in " + str(path))
        items = data.get("entries")
        if not isinstance(items, list) or len(items) != 1:
            raise AssertionError("bad staged entries in " + str(path))
        entries.append((path, items[0]))
    return entries


def check_staged_entry(path, entry, package, endpoint):
    check(set(entry.keys()) == STAGED_ENTRY_KEYS,
          "staged entry must keep the queue schema only: {}".format(sorted(entry.keys())))
    check(entry["id"] and path.name == entry["id"] + ".json",
          "staged filename must match its event id")
    check(entry["device_hash"] == HASH_A, "staged device hash mismatch")
    check(entry["package"] == package, "staged package mismatch")
    check(entry["endpoint"] == endpoint, "staged endpoint must stay bound")
    check(entry["attempts"] == 0 and entry["next_attempt_at"] == 0,
          "staged entry must start with zero attempts and no deadline")
    check(stat.S_IMODE(path.stat().st_mode) == 0o600,
          "staged file must have mode 0600")
    text = path.read_text(encoding="utf-8")
    for leak in SERIAL_LEAKS:
        check(leak not in text, "raw serial leaked into staged file")


def parse_reply_fields(reply):
    fields = {}
    for token in reply.split()[2:]:
        if "=" in token:
            key, value = token.split("=", 1)
            fields[key] = value
    return fields


def make_directory_readonly(path):
    saved = stat.S_IMODE(os.stat(path).st_mode)
    os.chmod(path, saved & ~0o222)
    return saved


class Fixture:
    def __init__(self, binary):
        self.binary = Path(binary).resolve()
        self.root = Path(tempfile.mkdtemp(prefix="appstore-install-report-e2e-"))
        self.bin = self.root / "bin"
        self.bin.mkdir(parents=True)
        self.registry_file = self.root / "registry.json"
        write_json(self.registry_file, {"apps": []})
        self.ca_cert, self.server_cert, self.server_key = make_certificates(
            self.root / "certs"
        )
        self.server = MockServer(self.server_cert, self.server_key)
        self.write_fake_tools()
        self.cases = {}

    def write_fake_tools(self):
        dpkg_query = self.bin / "dpkg-query"
        dpkg_query.write_text(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "args = sys.argv[1:]\n"
            "with open(os.environ['FAKE_DPKG_STATE'], encoding='utf-8') as source:\n"
            "    state = json.load(source)\n"
            "if '-L' in args:\n"
            "    package = args[args.index('-L') + 1]\n"
            "    item = state.get(package)\n"
            "    if item is None:\n"
            "        sys.exit(1)\n"
            "    files = item.get('files', [\n"
            "        '/usr/bin/' + package,\n"
            "        '/usr/share/APPLaunch/applications/' + package + '.desktop',\n"
            "    ])\n"
            "    print('\\n'.join(files))\n"
            "    sys.exit(0)\n"
            "package = args[-1]\n"
            "item = state.get(package)\n"
            "if item is None:\n"
            "    print('dpkg-query: no packages found matching ' + package, file=sys.stderr)\n"
            "    sys.exit(1)\n"
            "if item.get('query_error'):\n"
            "    print('database error', file=sys.stderr)\n"
            "    sys.exit(2)\n"
            "print('{}\\t{}'.format(item.get('status', 'ii '), item['version']))\n",
            encoding="utf-8",
        )
        dpkg_query.chmod(0o755)
        dpkg_deb = self.bin / "dpkg-deb"
        dpkg_deb.write_text(
            "#!/bin/sh\n"
            "case \"$3\" in\n"
            "    Package) printf 'demo-package\\n' ;;\n"
            "    Version) printf '1.2.0\\n' ;;\n"
            "    *) exit 1 ;;\n"
            "esac\n",
            encoding="utf-8",
        )
        dpkg_deb.chmod(0o755)
        curl = self.bin / "curl"
        curl.write_text(
            "#!/bin/sh\n"
            "set -eu\n"
            "out=\n"
            "url=\n"
            "while [ \"$#\" -gt 0 ]; do\n"
            "    case \"$1\" in\n"
            "        -o) out=$2; shift 2 ;;\n"
            "        -A|--connect-timeout|--max-time|-C) shift 2 ;;\n"
            "        -*) shift ;;\n"
            "        *) url=$1; shift ;;\n"
            "    esac\n"
            "done\n"
            "[ -n \"$out\" ] || exit 0\n"
            "cp \"$FAKE_REGISTRY\" \"$out\"\n",
            encoding="utf-8",
        )
        curl.chmod(0o755)

    def case(self, name):
        if name in self.cases:
            return self.cases[name]
        directory = self.root / "cases" / name
        state = directory / "state"
        cache = directory / "cache"
        app_root = directory / "app-root"
        inputs = directory / "inputs"
        for path in (state, cache, app_root / "applications", inputs):
            path.mkdir(parents=True, exist_ok=True)
        dpkg_state = directory / "dpkg-state.json"
        write_json(dpkg_state, {})
        serial_file = inputs / "fake-serial"
        env = dict(os.environ)
        for key in list(env):
            if key.lower() in ("http_proxy", "https_proxy", "all_proxy"):
                env.pop(key)
            if key.startswith("M5APPSTORE_INSTALL_REPORT_"):
                env.pop(key)
        env.update({
            "PATH": str(self.bin) + os.pathsep + env.get("PATH", ""),
            "M5APPSTORE_STATE_DIR": str(state),
            "M5APPSTORE_CACHE_DIR": str(cache),
            "M5APPSTORE_APP_ROOT": str(app_root),
            "M5APPSTORE_LOCALE": "en",
            "M5APPSTORE_HTTP_TRANSPORT": "curl",
            "M5APPSTORE_INSTALL_REPORT_SERIAL_FILE": str(serial_file),
            "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE": str(self.ca_cert),
            "M5APPSTORE_INSTALL_REPORT_URL": self.server.url(),
            "M5APPSTORE_INSTALL_REPORT_TIMEOUT": "1",
            "M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS": "0",
            "FAKE_DPKG_STATE": str(dpkg_state),
            "FAKE_REGISTRY": str(self.registry_file),
            "NO_PROXY": "localhost,127.0.0.1",
            "no_proxy": "localhost,127.0.0.1",
            "TZ": "Asia/Tokyo",
        })
        case = Case(self, name, directory, state, cache, app_root, serial_file, env)
        case.set_serial(SERIAL_A_RAW)
        self.cases[name] = case
        return case

    def close(self):
        self.server.close()
        shutil.rmtree(self.root, ignore_errors=True)


class Case:
    def __init__(self, fixture, name, directory, state, cache, app_root, serial_file, env):
        self.fixture = fixture
        self.name = name
        self.directory = directory
        self.state = state
        self.cache = cache
        self.app_root = app_root
        self.serial_file = serial_file
        self.env = env
        self.dpkg_state_path = directory / "dpkg-state.json"
        self.results = []

    def set_serial(self, raw):
        if raw is None:
            if self.serial_file.exists():
                self.serial_file.unlink()
            return
        write_bytes(self.serial_file, raw)

    def set_dpkg(self, packages):
        state = {}
        for package, version in packages.items():
            state[package] = {"version": version}
        write_json(self.dpkg_state_path, state)

    def set_dpkg_raw(self, state):
        write_json(self.dpkg_state_path, state)

    def pending_path(self):
        return self.state / "pending-package.json"

    def queue_path(self):
        return self.state / "install-reports.json"

    def queue_bytes(self):
        path = self.queue_path()
        if not path.exists():
            return None
        return path.read_bytes()

    def queue_entries(self):
        path = self.queue_path()
        if not path.exists():
            return []
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except Exception:
            return []
        entries = data.get("entries", [])
        return entries if isinstance(entries, list) else []

    def installed(self):
        path = self.state / "installed.json"
        if not path.exists():
            return {}
        return json.loads(path.read_text(encoding="utf-8"))

    def app_snapshot(self, package="demo-package", version="1.2.0"):
        return {
            "uuid": "app-id",
            "share_code": "demo",
            "title": "Demo",
            "version": version,
            "review_status": "approved",
            "download": {
                "type": "deb",
                "package": package,
                "url": "https://example.invalid/demo.deb",
                "md5": "0" * 32,
            },
            "app": {
                "applaunch": {
                    "desktop_entry": "applications/demo.desktop",
                    "exec": "/usr/bin/demo-package",
                }
            },
        }

    def write_pending(self, tx, action="install", app_id="app-id",
                      package="demo-package", expected="1.2.0",
                      previous_installed=False, previous_version="",
                      helper_completed=True, app_snapshot=None, extra=None):
        if app_snapshot is None:
            app_snapshot = self.app_snapshot(package=package, version=expected)
        pending = {
            "schema_version": 2,
            "transaction_id": tx,
            "action": action,
            "app_id": app_id,
            "package": package,
            "created_at": "2026-01-01T00:00:00+0000",
            "helper_completed": helper_completed,
            "previously_installed": previous_installed,
            "previous_version": previous_version,
            "expected_version": expected,
            "expected_package_version": expected,
            "deb_path": str(self.cache / "downloads" / "demo.deb"),
            "app_snapshot": app_snapshot,
        }
        if action == "uninstall":
            pending.pop("expected_package_version", None)
        if extra:
            pending.update(extra)
        write_json(self.pending_path(), pending)

    def run(self, args, extra_env=None, timeout=15):
        return self.run_binary(self.fixture.binary, args, extra_env=extra_env, timeout=timeout)

    def run_binary(self, binary, args, extra_env=None, timeout=15):
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        started = time.monotonic()
        process = subprocess.run(
            [str(binary)] + list(args),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
        )
        elapsed = time.monotonic() - started
        combined = process.stdout + process.stderr
        ALL_OUTPUT_BYTES.append(combined)
        result = Result(
            process.returncode,
            combined.decode("utf-8", errors="replace"),
            elapsed,
        )
        self.results.append(result)
        return result

    def finalize(self, tx, action="install", app_id="app-id", extra_env=None, **pending_args):
        self.write_pending(tx, action=action, app_id=app_id, **pending_args)
        return self.run(["--finalize-package", action, app_id, tx], extra_env=extra_env)


def start_harness_process(case, harness, args, extra_env=None):
    env = dict(case.env)
    if extra_env:
        env.update(extra_env)
    return subprocess.Popen(
        [str(harness)] + list(args),
        env=env,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )


def finish_process(process, started, timeout=20.0):
    try:
        stdout, stderr = process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        stdout, stderr = process.communicate()
        combined = stdout + stderr
        ALL_OUTPUT_BYTES.append(combined.encode("utf-8", "replace"))
        raise AssertionError("harness timed out: " + combined)
    combined = stdout + stderr
    ALL_OUTPUT_BYTES.append(combined.encode("utf-8", "replace"))
    elapsed = time.monotonic() - started
    return Result(process.returncode, combined, elapsed)


def driver_command(process, command, timeout=5.0):
    if process.poll() is not None:
        stdout, stderr = process.communicate()
        raise AssertionError("harness exited early: " + stdout + stderr)
    process.stdin.write(command + "\n")
    process.stdin.flush()
    ready, _, _ = select.select([process.stdout], [], [], timeout)
    if not ready:
        raise AssertionError("harness command timed out: " + command)
    reply = process.stdout.readline()
    if not reply:
        raise AssertionError("harness closed output while handling: " + command)
    return reply.strip()


def validate_request(record, expected_hash, expected_package):
    check(record["method"] == "POST", "report must use POST")
    check(record["path"] == "/v1/installations",
          "report path must be /v1/installations, got " + record["path"])
    headers = record["headers"]
    check(headers.get("content-type") == "application/json",
          "Content-Type must be application/json, got " +
          repr(headers.get("content-type")))
    body = record["body"]
    check(isinstance(body, bytes), "body must be bytes")
    check(0 < len(body) <= 1024, "body must be UTF-8 within 1024 bytes")
    text = body.decode("utf-8")
    parsed = json.loads(text)
    check(isinstance(parsed, dict), "request body must be a JSON object")
    check(set(parsed.keys()) == {"schema_version", "device_hash", "package"},
          "body must contain only schema_version/device_hash/package: " +
          repr(sorted(parsed.keys())))
    check(type(parsed["schema_version"]) is int and parsed["schema_version"] == 1,
          "schema_version must be numeric 1")
    check(isinstance(parsed["device_hash"], str) and
          len(parsed["device_hash"]) == 64 and
          all(ch in "0123456789abcdef" for ch in parsed["device_hash"]),
          "device_hash must be 64 lower-case hex characters")
    check(parsed["device_hash"] == expected_hash,
          "device_hash mismatch: {} != {}".format(parsed["device_hash"], expected_hash))
    check(isinstance(parsed["package"], str) and parsed["package"] == expected_package,
          "package mismatch: {} != {}".format(parsed["package"], expected_package))
    check(text.encode("utf-8") == body, "body must be canonical UTF-8 bytes")
    for leak in SERIAL_LEAKS:
        check(leak.encode("ascii") not in body,
              "raw serial leaked into request body")
        check(leak not in record["path"], "raw serial leaked into request path")
        for name, value in record["header_items"]:
            check(leak.lower() not in value.lower(),
                  "raw serial leaked into header " + name)


def flow_case(fixture):
    case = fixture.case("flow")
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-install", action="install", package="demo-package",
        expected="1.2.0", previous_installed=False,
    )
    check(result.rc == 0, "install finalize failed: " + result.output)
    check("PACKAGE_RESULT\tinstall\tapp-id\tdemo-package\t1.2.0" in result.output,
          "install result missing: " + result.output)
    check(not case.pending_path().exists(), "pending must be removed after success")
    check("app-id" in case.installed(), "installed record must be written")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary failed: " + result.output)
    check(fixture.server.request_count() == 1,
          "install should send exactly one report, got {}".format(
              fixture.server.request_count()))
    validate_request(fixture.server.requests[0], HASH_A, "demo-package")
    check(fixture.server.unique_keys == {(HASH_A, "demo-package")},
          "server unique pair mismatch")
    check(case.queue_entries() == [], "queue must be empty after delivery")

    result = case.finalize(
        "tx-reinstall", action="reinstall", package="demo-package",
        expected="1.2.0", previous_installed=True, previous_version="1.2.0",
    )
    check(result.rc == 0, "reinstall finalize failed: " + result.output)
    check(case.run(["--summary"]).rc == 0, "summary after reinstall failed")
    check(fixture.server.request_count() == 2,
          "reinstall must trigger another report")
    validate_request(fixture.server.requests[1], HASH_A, "demo-package")
    check(len(fixture.server.unique_keys) == 1,
          "server dedup must keep one pair for reinstall")

    case.set_dpkg({"demo-package": "1.3.0"})
    result = case.finalize(
        "tx-upgrade", action="upgrade", package="demo-package",
        expected="1.3.0", previous_installed=True, previous_version="1.2.0",
    )
    check(result.rc == 0, "upgrade finalize failed: " + result.output)
    check("UPGRADED" in result.output, "upgrade output missing")
    check(case.run(["--summary"]).rc == 0, "summary after upgrade failed")
    check(fixture.server.request_count() == 3,
          "upgrade with version change must trigger a report")
    validate_request(fixture.server.requests[2], HASH_A, "demo-package")
    check(len(fixture.server.unique_keys) == 1,
          "upgrade must not create a new server key")

    case.set_dpkg({})
    result = case.finalize(
        "tx-uninstall", action="uninstall", package="demo-package",
        previous_installed=True, previous_version="1.3.0",
    )
    check(result.rc == 0, "uninstall finalize failed: " + result.output)
    check("UNINSTALLED" in result.output, "uninstall output missing")
    check(case.run(["--summary"]).rc == 0, "summary after uninstall failed")
    check(fixture.server.request_count() == 3,
          "uninstall must not send a report")
    check((HASH_A, "demo-package") in fixture.server.unique_keys,
          "uninstall must not remove the server pair")

    case.set_dpkg({"demo-package": "1.3.0"})
    check(case.run(["--summary"]).rc == 0, "browse summary failed")
    check(fixture.server.request_count() == 3,
          "browsing installed applications must not send a report")


def negative_case(fixture):
    case = fixture.case("negative")
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    case.set_dpkg({"demo-package": "1.1.0"})
    result = case.finalize(
        "tx-wrong-version", action="install", package="demo-package",
        expected="1.2.0",
    )
    check(result.rc != 0, "wrong version finalize must fail")
    check(case.run(["--summary"]).rc == 0, "summary after failed install failed")
    check(fixture.server.request_count() == 0,
          "failed version verification must not send a report")

    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-incomplete", action="install", package="demo-package",
        expected="1.2.0", helper_completed=False,
    )
    check(result.rc != 0, "incomplete finalize must fail")
    check(fixture.server.request_count() == 0,
          "incomplete install must not send a report")
    check(case.queue_entries() == [],
          "incomplete install must not queue a report")
    case.pending_path().unlink()

    case.set_dpkg({})
    result = case.finalize(
        "tx-rollback", action="install", package="demo-package",
        expected="1.2.0",
        extra={
            "repair_requested": True,
            "repair_completed": True,
            "repair_outcome": "rolled_back",
        },
    )
    check(result.rc == 0, "rollback finalize failed: " + result.output)
    check("PACKAGE_RESULT\trepair-rollback" in result.output,
          "rollback result missing: " + result.output)

    case.set_dpkg({"demo-package": "1.1.0"})
    result = case.finalize(
        "tx-restore", action="upgrade", package="demo-package",
        expected="1.2.0", previous_installed=True, previous_version="1.1.0",
        extra={
            "repair_requested": True,
            "repair_completed": True,
            "repair_outcome": "restored",
        },
    )
    check(result.rc == 0, "restored finalize failed: " + result.output)
    check("PACKAGE_RESULT\trepair-restored\tapp-id\tdemo-package\t1.1.0" in result.output,
          "restored result missing: " + result.output)
    check(case.run(["--summary"]).rc == 0, "summary after rollback/restore failed")
    check(fixture.server.request_count() == 0,
          "rollback/restored installs must not send reports")


def strict_package_case(fixture):
    case = fixture.case("strict")
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    case.set_dpkg({"demo-package": "1.2.0"})
    variants = []
    snapshot = case.app_snapshot()
    del snapshot["download"]["package"]
    variants.append(("missing-download-package", snapshot))
    variants.append(("mismatched-package", case.app_snapshot(package="other-package")))
    variants.append(("invalid-package", case.app_snapshot(package="Bad_Package")))
    variants.append(("empty-package", case.app_snapshot(package="")))
    for index, (label, app_snapshot) in enumerate(variants):
        result = case.finalize(
            "tx-strict-{}".format(index), action="install", package="demo-package",
            expected="1.2.0", app_snapshot=app_snapshot,
        )
        check(result.rc == 0,
              "install success must be unaffected for {}: {}".format(label, result.output))
        check("PACKAGE_RESULT\tinstall\tapp-id\tdemo-package\t1.2.0" in result.output,
              "install result missing for " + label)
        check(case.run(["--summary"]).rc == 0, "summary failed for " + label)
        check(fixture.server.request_count() == 0,
              "strict package validation must reject " + label)
        check(case.queue_entries() == [],
              "invalid package source must not be queued for " + label)


def cross_device_case(fixture):
    case = fixture.case("cross")
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    case.set_serial(SERIAL_A_RAW)
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize("tx-a-demo", action="install", package="demo-package",
                           expected="1.2.0")
    check(result.rc == 0, "device A install failed: " + result.output)
    check(case.run(["--summary"]).rc == 0, "device A summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "demo-package")

    case.set_serial(SERIAL_B_RAW)
    result = case.finalize("tx-b-demo", action="install", package="demo-package",
                           expected="1.2.0")
    check(result.rc == 0, "device B install failed: " + result.output)
    check(case.run(["--summary"]).rc == 0, "device B summary failed")
    validate_request(fixture.server.requests[-1], HASH_B, "demo-package")

    case.set_serial(SERIAL_A_RAW)
    case.set_dpkg({"demo-package": "1.2.0", "other-package": "0.5.0"})
    result = case.finalize("tx-a-other", app_id="other-app", action="install",
                           package="other-package", expected="0.5.0",
                           app_snapshot=case.app_snapshot(
                               package="other-package", version="0.5.0"))
    check(result.rc == 0, "other-package install failed: " + result.output)
    check(case.run(["--summary"]).rc == 0, "other-package summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "other-package")
    check(fixture.server.unique_keys == {
        (HASH_A, "demo-package"),
        (HASH_B, "demo-package"),
        (HASH_A, "other-package"),
    }, "unexpected server de-duplication keys: {}".format(fixture.server.unique_keys))
    check(fixture.server.request_count() == 3,
          "expected three reports across devices/packages")


def retry_case(fixture):
    case = fixture.case("retry")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    for status in (500, 408, 429):
        package = "retry-{}".format(status)
        fixture.server.status = status
        fixture.server.reset_requests()
        case.set_dpkg({package: "1.0.0"})
        result = case.finalize(
            "tx-{}".format(status), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        check(result.rc == 0, "install finalize failed for {}: {}".format(
            status, result.output))
        check(fixture.server.request_count(package) == 1,
              "successful install should attempt a report immediately")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["package"] == package,
              "retryable status {} must retain queue entry".format(status))
        check(entries[0]["attempts"] == 1,
              "finalize attempt should persist attempts=1")
        result = case.run(["--summary"])
        check(result.rc == 0, "summary must succeed even when report fails")
        check(fixture.server.request_count(package) == 2,
              "summary should retry the due entry once")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["attempts"] == 2,
              "attempts must accumulate across failures")

        fixture.server.status = 200
        if status == 429:
            result = case.run(["--sync"])
            check(result.rc == 0 and "SYNC\t1\t0\t0\t0" in result.output,
                  "sync trigger failed: " + result.output)
        else:
            result = case.run(["--summary"])
            check(result.rc == 0, "retry summary failed: " + result.output)
        check(fixture.server.request_count(package) == 3,
              "status {} should be delivered after process restart".format(status))
        validate_request(fixture.server.requests[-1], HASH_A, package)
        check(case.queue_entries() == [],
              "queue must clear after status {} succeeds".format(status))
        check((HASH_A, package) in fixture.server.unique_keys,
              "server must record delivered pair for status {}".format(status))
        check(case.run(["--summary"]).rc == 0, "final summary failed")
        check(fixture.server.request_count(package) == 3,
              "delivered report must not be sent again")

    # Offline connection failure: retain and retry when the endpoint becomes available.
    fixture.server.status = 200
    fixture.server.reset_requests()
    offline_endpoint = fixture.server.url()
    offline_port = fixture.server.port
    fixture.server.close()
    case.set_dpkg({"offline-pkg": "1.0.0"})
    result = case.finalize(
        "tx-offline", action="install", package="offline-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="offline-pkg", version="1.0.0"),
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": offline_endpoint},
    )
    check(result.rc == 0, "offline install failed: " + result.output)
    check(result.elapsed < 4.0, "offline install report attempt must be bounded")
    check(any(entry["package"] == "offline-pkg" for entry in case.queue_entries()),
          "offline failure at finalize must retain queue entry")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary must survive connection failure")
    check(any(entry["package"] == "offline-pkg" for entry in case.queue_entries()),
          "offline failure must retain queue entry")
    check(result.elapsed < 4.0, "offline summary must be bounded")
    fixture.server = MockServer(
        fixture.server_cert, fixture.server_key, port=offline_port)
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.reset_requests()
    result = case.run(["--summary"])
    check(result.rc == 0, "online summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "offline-pkg")
    check(case.queue_entries() == [], "offline entry must clear after delivery")

    # Timeout: bounded, retained, then delivered on a later startup.
    fixture.server.reset_requests()
    case.set_dpkg({"timeout-pkg": "1.0.0"})
    fixture.server.delay = 2.0
    result = case.finalize(
        "tx-timeout", action="install", package="timeout-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="timeout-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "timeout install failed: " + result.output)
    check(result.elapsed < 4.0,
          "finalize report timeout must be bounded, took {:.2f}s".format(result.elapsed))
    check(any(entry["package"] == "timeout-pkg" for entry in case.queue_entries()),
          "timeout at finalize must retain queue entry")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary must survive report timeout")
    check(result.elapsed < 4.0,
          "report timeout must be bounded, took {:.2f}s".format(result.elapsed))
    check(any(entry["package"] == "timeout-pkg" for entry in case.queue_entries()),
          "timeout must retain queue entry")
    fixture.server.delay = 0.0
    result = case.run(["--summary"])
    check(result.rc == 0, "summary after timeout recovery failed")
    validate_request(fixture.server.requests[-1], HASH_A, "timeout-pkg")
    check(case.queue_entries() == [], "timeout entry must clear after delivery")
    check(fixture.server.request_count("timeout-pkg") == 3,
          "timeout attempts plus final delivery expected")


def permanent_case(fixture):
    case = fixture.case("permanent")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.status = 422
    case.set_dpkg({"bad-422-pkg": "1.0.0"})
    result = case.finalize(
        "tx-422", action="install", package="bad-422-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="bad-422-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "422 install failed: " + result.output)
    result = case.run(["--summary"])
    check(result.rc == 0, "summary must survive 422")
    check(fixture.server.request_count("bad-422-pkg") == 1,
          "422 must be attempted once")
    check(case.queue_entries() == [], "422 must not remain queued")
    check(case.run(["--summary"]).rc == 0, "summary after 422 failed")
    check(fixture.server.request_count("bad-422-pkg") == 1,
          "422 must not loop on later startup")
    fixture.server.reset_requests()

    def status_for(method, path, body):
        try:
            parsed = json.loads(body.decode("utf-8"))
        except Exception:
            return 200
        return 422 if parsed.get("package") == "bad-one" else 200

    fixture.server.status = 500
    case.set_dpkg({"bad-one": "1.0.0", "good-two": "2.0.0"})
    result = case.finalize(
        "tx-bad-one", action="install", package="bad-one", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="bad-one", version="1.0.0"),
    )
    check(result.rc == 0, "bad-one install failed: " + result.output)
    result = case.finalize(
        "tx-good-two", action="install", package="good-two", expected="2.0.0",
        app_snapshot=case.app_snapshot(package="good-two", version="2.0.0"),
    )
    check(result.rc == 0, "good-two install failed: " + result.output)
    check(len(case.queue_entries()) == 2, "two events should be queued")
    fixture.server.reset_requests()
    fixture.server.status = status_for
    check(case.run(["--summary"]).rc == 0, "summary with mixed queue failed")
    check(fixture.server.request_count("bad-one") == 1,
          "bad package should be attempted once")
    check(fixture.server.request_count("good-two") == 1,
          "single bad package must not block the next package")
    check(case.queue_entries() == [], "mixed queue must be fully settled")
    check((HASH_A, "good-two") in fixture.server.unique_keys,
          "good package must be accepted")
    check((HASH_A, "bad-one") not in fixture.server.unique_keys,
          "rejected package must not enter server unique set")

    # Redirects must not be followed and must not cause a retry loop.
    fixture.server.reset_requests()
    fixture.server.status = 302
    fixture.server.extra_headers = {"Location": fixture.server.url() + "/redirected"}
    case.set_dpkg({"redirect-pkg": "1.0.0"})
    result = case.finalize(
        "tx-redirect", action="install", package="redirect-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="redirect-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "redirect install failed: " + result.output)
    check(case.run(["--summary"]).rc == 0, "summary with redirect failed")
    check(len(fixture.server.requests) == 1,
          "redirect must not be followed, got {}".format(
              [item["path"] for item in fixture.server.requests]))
    check(fixture.server.requests[0]["path"] == "/v1/installations",
          "only the configured endpoint path may be requested")
    check(case.queue_entries() == [], "tentative redirect handling must not loop")
    fixture.server.extra_headers = {}
    fixture.server.status = 200

    # TLS verification and hostname verification remain enabled.
    case.set_dpkg({"tls-pkg": "1.0.0"})
    fixture.server.reset_requests()
    result = case.finalize(
        "tx-tls", action="install", package="tls-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="tls-pkg", version="1.0.0"),
        extra_env={"M5APPSTORE_INSTALL_REPORT_CA_BUNDLE": ""},
    )
    check(result.rc == 0, "TLS install failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "untrusted certificate at finalize must fail before sending an HTTP request")
    check(any(entry["package"] == "tls-pkg" for entry in case.queue_entries()),
          "TLS failure must retain queue entry")
    result = case.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE": "",
    })
    check(result.rc == 0, "summary must survive untrusted CA failure")
    check(fixture.server.request_count() == 0,
          "untrusted certificate must fail before sending an HTTP request")
    check(any(entry["package"] == "tls-pkg" for entry in case.queue_entries()),
          "untrusted CA must retain queue entry")
    result = case.run(["--summary"])
    check(result.rc == 0, "TLS recovery summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "tls-pkg")
    check(case.queue_entries() == [], "TLS queue must clear after trusted retry")

    # Hostname verification failure stays bound to its configured endpoint.
    fixture.server.reset_requests()
    case.set_dpkg({"tls-host-pkg": "1.0.0"})
    wrong_host = {
        "M5APPSTORE_INSTALL_REPORT_URL": fixture.server.url(host="127.0.0.1"),
    }
    result = case.finalize(
        "tx-tls-host", action="install", package="tls-host-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="tls-host-pkg", version="1.0.0"),
        extra_env=wrong_host,
    )
    check(result.rc == 0, "hostname mismatch install failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "hostname mismatch must fail before sending an HTTP request")
    check(any(entry["package"] == "tls-host-pkg" for entry in case.queue_entries()),
          "hostname mismatch must retain queue entry")
    result = case.run(["--summary"], extra_env=wrong_host)
    check(result.rc == 0, "summary must survive hostname verification failure")
    check(fixture.server.request_count() == 0,
          "hostname mismatch must not send even on retry")


def no_config_and_bad_serial_case(fixture):
    case = fixture.case("disabled")
    fixture.server.reset_requests()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-disabled", action="install", package="demo-package", expected="1.2.0",
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": ""},
    )
    check(result.rc == 0, "no-config install failed: " + result.output)
    result = case.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_URL": "",
    })
    check(result.rc == 0, "no-config summary failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "unconfigured endpoint must not send requests")
    check(not case.queue_path().exists(),
          "unconfigured endpoint must not create a queue or collect identifier")

    case2 = fixture.case("http-endpoint")
    case2.set_dpkg({"demo-package": "1.2.0"})
    result = case2.finalize(
        "tx-http", action="install", package="demo-package", expected="1.2.0",
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": "http://localhost/v1/installations"},
    )
    check(result.rc == 0, "invalid endpoint install failed: " + result.output)
    result = case2.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_URL": "http://localhost/v1/installations",
    })
    check(result.rc == 0, "invalid endpoint summary failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "plain HTTP endpoint must not send reports")
    check(not case2.queue_path().exists(),
          "plain HTTP endpoint must not create a queue")

    case3 = fixture.case("bad-serial")
    fixture.server.reset_requests()
    case3.set_dpkg({"serial-pkg": "1.0.0"})
    invalid_serials = [
        None,
        b"",
        b"0000000000000000",
        b"00001234abcdef0",
        b"00001234abcdef012",
        b"zzzzzzzzzzzzzzzz",
        b"00001234ABCDEF0G",
        b"  \r\n\x00",
        b"00001234\x00abcdef0",
    ]
    for index, raw in enumerate(invalid_serials):
        case3.set_serial(raw)
        result = case3.finalize(
            "tx-serial-{}".format(index), action="install", package="serial-pkg",
            expected="1.0.0",
            app_snapshot=case3.app_snapshot(package="serial-pkg", version="1.0.0"),
        )
        check(result.rc == 0,
              "install must succeed without a valid serial: " + result.output)
        check("PACKAGE_RESULT\tinstall\tapp-id\tserial-pkg\t1.0.0" in result.output,
              "install result missing for invalid serial")
        check(case3.run(["--summary"]).rc == 0,
              "summary with invalid serial failed")
        check(fixture.server.request_count() == 0,
              "invalid serial must not fabricate an identifier or send")
        check(case3.queue_entries() == [],
              "invalid serial must not queue a report")


def concurrent_enqueue_during_flush_case(fixture):
    case = fixture.case("concurrent")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.extra_headers = {}
    fixture.server.status = 500
    fixture.server.delay = 0.0
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "5"
    case.set_dpkg({"slow-pkg": "1.0.0"})
    result = case.finalize(
        "tx-slow", action="install", package="slow-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="slow-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "slow install failed: " + result.output)
    check(len(case.queue_entries()) == 1,
          "slow package should remain queued after 500")
    fixture.server.reset_requests()
    fixture.server.status = 200
    fixture.server.delay = 1.5
    process = subprocess.Popen(
        [str(fixture.binary), "--summary"],
        env=case.env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    wait_until(
        lambda: fixture.server.request_count("slow-pkg") == 1,
        timeout=5.0,
        message="slow report was not started",
    )
    case.set_dpkg({"slow-pkg": "1.0.0", "new-pkg": "2.0.0"})
    result = case.finalize(
        "tx-new", action="install", package="new-pkg", expected="2.0.0",
        app_snapshot=case.app_snapshot(package="new-pkg", version="2.0.0"),
    )
    check(result.rc == 0, "new install failed during flush: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 2,
          "queue must contain the in-flight and new entry, got {}".format(entries))
    stdout, stderr = process.communicate(timeout=10)
    ALL_OUTPUT_BYTES.append(stdout + stderr)
    check(process.returncode == 0,
          "summary process failed: " + (stdout + stderr).decode("utf-8", "replace"))
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "new-pkg",
          "flush must remove only delivered entry and keep concurrent addition: {}".format(
              entries))
    validate_request(fixture.server.requests[0], HASH_A, "slow-pkg")
    fixture.server.delay = 0.0
    result = case.run(["--summary"])
    check(result.rc == 0, "summary for new entry failed: " + result.output)
    check(case.queue_entries() == [], "new entry must clear after delivery")
    validate_request(fixture.server.requests[-1], HASH_A, "new-pkg")
    check((HASH_A, "slow-pkg") in fixture.server.unique_keys and
          (HASH_A, "new-pkg") in fixture.server.unique_keys,
          "both concurrent events must be delivered")
    check(fixture.server.request_count() == 2,
          "only one request per event expected")


def reconcile_after_exit_case(fixture):
    case = fixture.case("reconcile")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"reconcile-pkg": "3.1.0"})
    case.write_pending(
        "tx-reconcile", action="upgrade", package="reconcile-pkg",
        expected="3.1.0", previous_installed=True, previous_version="3.0.0",
        helper_completed=False,
        app_snapshot=case.app_snapshot(package="reconcile-pkg", version="3.1.0"),
    )
    result = case.run(["--summary"])
    check(result.rc == 0, "reconcile summary failed: " + result.output)
    check(not case.pending_path().exists(),
          "reconciliation must finalize the completed background update")
    check("reconcile-app" not in case.installed() and "app-id" in case.installed(),
          "installed record must be updated by reconciliation")
    check(fixture.server.request_count() == 1,
          "reconciled success must trigger exactly one report")
    validate_request(fixture.server.requests[0], HASH_A, "reconcile-pkg")
    check(case.queue_entries() == [], "reconciled report must be delivered")
    result = case.run(["--summary"])
    check(result.rc == 0, "second reconcile summary failed")
    check(fixture.server.request_count() == 1,
          "reading completed reconciliation again must not rebuild an event")


def merge_and_resend_case(fixture):
    case = fixture.case("merge")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"merge-pkg": "1.0.0"})
    result = case.finalize(
        "tx-merge-1", action="install", package="merge-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="merge-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "first merge install failed: " + result.output)
    check(len(case.queue_entries()) == 1, "first event should be queued")
    result = case.finalize(
        "tx-merge-2", action="install", package="merge-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="merge-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "second merge install failed: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "merge-pkg",
          "pending duplicate hash+package entries must merge")
    check(entries[0]["attempts"] == 2,
          "merged entry must keep accumulated attempts")
    check(fixture.server.request_count("merge-pkg") == 2,
          "both failed attempts should have been sent")

    fixture.server.status = 200
    result = case.run(["--summary"])
    check(result.rc == 0, "summary after merge failure failed: " + result.output)
    check(fixture.server.request_count("merge-pkg") == 3,
          "merged entry should be delivered once")
    validate_request(fixture.server.requests[-1], HASH_A, "merge-pkg")
    check(case.queue_entries() == [], "merged queue must clear after delivery")
    check(fixture.server.unique_keys == {(HASH_A, "merge-pkg")},
          "duplicate uploads must count as one server unique key")

    result = case.finalize(
        "tx-merge-3", action="install", package="merge-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="merge-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "post-success install failed: " + result.output)
    check(case.queue_entries() == [], "post-success event should be delivered")
    check(fixture.server.request_count("merge-pkg") == 4,
          "confirmed success must not block a later install report")
    validate_request(fixture.server.requests[-1], HASH_A, "merge-pkg")
    check(fixture.server.unique_keys == {(HASH_A, "merge-pkg")},
          "server unique key count stays one after resend")


def endpoint_switch_case(fixture):
    case = fixture.case("endpoint-switch")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"switch-pkg": "1.0.0"})
    result = case.finalize(
        "tx-switch-a", action="install", package="switch-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="switch-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "endpoint A install failed: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["endpoint"] == fixture.server.url(),
          "queued event must be bound to its original endpoint")
    check(fixture.server.request_count() == 1,
          "job A should have attempted its own endpoint")

    server_b = MockServer(fixture.server_cert, fixture.server_key)
    try:
        server_b.status = 200
        server_b.delay = 0.0
        server_b.reset_requests()
        result = case.run(["--summary"], extra_env={
            "M5APPSTORE_INSTALL_REPORT_URL": server_b.url(),
        })
        check(result.rc == 0, "summary on switched endpoint failed: " + result.output)
        check(server_b.request_count() == 0,
              "old endpoint-bound event must not be sent to a new service")
        check(fixture.server.request_count() == 1,
              "switching endpoints must not resend to the old service either")
        check(case.queue_entries()[0]["endpoint"] == fixture.server.url(),
              "unmatched event must remain bound to its original endpoint")

        case.set_dpkg({"switch-pkg": "1.0.0", "switch-b": "2.0.0"})
        result = case.finalize(
            "tx-switch-b", action="install", package="switch-b", expected="2.0.0",
            app_snapshot=case.app_snapshot(package="switch-b", version="2.0.0"),
            extra_env={"M5APPSTORE_INSTALL_REPORT_URL": server_b.url()},
        )
        check(result.rc == 0, "endpoint B install failed: " + result.output)
        check(server_b.request_count("switch-b") == 1,
              "new install on endpoint B must report to endpoint B")
        validate_request(server_b.requests[-1], HASH_A, "switch-b")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["package"] == "switch-pkg",
              "old endpoint event must remain queued while B event is delivered")

        fixture.server.status = 200
        fixture.server.reset_requests()
        result = case.run(["--summary"])
        check(result.rc == 0, "summary back on endpoint A failed: " + result.output)
        check(fixture.server.request_count("switch-pkg") == 1,
              "event must deliver when its original endpoint is configured again")
        validate_request(fixture.server.requests[-1], HASH_A, "switch-pkg")
        check(case.queue_entries() == [], "endpoint A queue should clear")
        check(server_b.request_count() == 1,
              "endpoint A event must never reach endpoint B")
    finally:
        server_b.close()


def backoff_and_busy_slot_case(fixture):
    case = fixture.case("backoff")
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "2"
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    before = int(time.time())
    case.set_dpkg({"backoff-pkg": "1.0.0", "fresh-pkg": "1.0.0"})
    result = case.finalize(
        "tx-backoff", action="install", package="backoff-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="backoff-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "backoff install failed: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["attempts"] == 1,
          "failed event should persist attempts=1")
    scheduled = entries[0]["next_attempt_at"]
    check(scheduled >= before + 1,
          "persisted attempts must schedule a backoff deadline")

    fixture.server.status = 200
    fixture.server.reset_requests()
    result = case.finalize(
        "tx-fresh", action="install", package="fresh-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="fresh-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "fresh install failed: " + result.output)
    check(fixture.server.request_count("fresh-pkg") == 1,
          "new due event must be delivered while an older entry is backing off")
    check(fixture.server.request_count("backoff-pkg") == 0,
          "backed-off entry must not be attempted before its deadline")
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "backoff-pkg",
          "only backed-off entry should remain queued")
    check(entries[0]["attempts"] == 1 and entries[0]["next_attempt_at"] == scheduled,
          "skipping a backed-off entry must not consume an attempt")

    result = case.run(["--summary"])
    check(result.rc == 0, "throttled summary failed: " + result.output)
    check(fixture.server.request_count("backoff-pkg") == 0,
          "immediate refresh must not bypass persisted backoff")
    check(len(case.queue_entries()) == 1 and
          case.queue_entries()[0]["attempts"] == 1,
          "throttled refresh must keep the persisted schedule")

    wait = max(0.0, scheduled - time.time() + 0.3)
    if wait > 0:
        time.sleep(wait)
    result = case.run(["--summary"])
    check(result.rc == 0, "summary after backoff elapsed failed: " + result.output)
    check(fixture.server.request_count("backoff-pkg") == 1,
          "event must deliver once backoff deadline passes")
    validate_request(fixture.server.requests[-1], HASH_A, "backoff-pkg")
    check(case.queue_entries() == [], "backoff queue should clear after delivery")


def batch_cap_case(fixture):
    case = fixture.case("batch-cap")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    packages = ["batch-pkg-{}".format(index) for index in range(5)]
    case.set_dpkg({package: "1.0.0" for package in packages})
    for index, package in enumerate(packages):
        result = case.finalize(
            "tx-batch-{}".format(index), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        check(result.rc == 0,
              "batch install failed for {}: {}".format(package, result.output))
    check(len(case.queue_entries()) == 5, "all failed events should remain queued")

    fixture.server.status = 200
    fixture.server.reset_requests()
    result = case.run(["--summary"])
    check(result.rc == 0, "first batch summary failed: " + result.output)
    successes = [record for record in fixture.server.requests
                 if record["response_status"] == 200]
    check(len(successes) == 4,
          "one refresh must send at most four due requests, got {}".format(
              len(successes)))
    check(len(case.queue_entries()) == 1,
          "remaining due event must stay queued for a later refresh")
    result = case.run(["--summary"])
    check(result.rc == 0, "second batch summary failed: " + result.output)
    successes = [record for record in fixture.server.requests
                 if record["response_status"] == 200]
    check(len(successes) == 5, "second refresh should deliver the remaining event")
    check(case.queue_entries() == [], "batch queue should clear after two refreshes")
    check(len(fixture.server.unique_keys) == 5,
          "five distinct packages should create five unique server keys")


def summary_reconcile_single_flush_case(fixture):
    case = fixture.case("summary-reconcile-single-flush")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "0"
    endpoint = fixture.server.url()
    pre_packages = ["pre-pkg-{}".format(index) for index in range(4)]
    write_json(case.queue_path(), {
        "schema_version": 1,
        "entries": [
            {
                "id": "pre-entry-{}".format(index),
                "device_hash": HASH_A,
                "package": package,
                "endpoint": endpoint,
                "attempts": 0,
                "next_attempt_at": 0,
            }
            for index, package in enumerate(pre_packages)
        ],
    })
    case.set_dpkg({"reconcile-500-pkg": "1.0.0"})
    case.write_pending(
        "tx-reconcile-500", action="install", package="reconcile-500-pkg",
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package="reconcile-500-pkg", version="1.0.0"),
    )
    result = case.run(["--summary"])
    check(result.rc == 0, "summary with 500 reconcile failed: " + result.output)
    check(not case.pending_path().exists(),
          "summary reconciliation must finalize the pending transaction")
    check(fixture.server.request_count() == 4,
          "one summary command must flush at most one four-entry batch, got {}".format(
              fixture.server.request_count()))
    sent = [json.loads(record["body"].decode("utf-8"))["package"]
            for record in fixture.server.requests]
    check(len(set(sent)) == 4,
          "a single summary command must not retry an entry twice: {}".format(sent))
    check(all(record["response_status"] == 500 for record in fixture.server.requests),
          "all regression requests should observe 500")
    entries = case.queue_entries()
    check(len(entries) == 5,
          "reconciled install plus four pre-existing entries must stay queued after 500")
    check("reconcile-500-pkg" in {entry["package"] for entry in entries},
          "reconciled successful install must be recorded despite 500")
    check(sum(entry["attempts"] for entry in entries) == 4 and
          max(entry["attempts"] for entry in entries) == 1,
          "each due entry must be attempted once in one summary command: {}".format(entries))


def historical_queue_no_trigger_case(fixture):
    case = fixture.case("historical-no-trigger")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 500
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"history-pkg": "1.0.0"})
    result = case.finalize(
        "tx-history", action="install", package="history-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="history-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "history install failed: " + result.output)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "history-pkg" and
          entries[0]["attempts"] == 1,
          "history install should leave one failed pending item")
    history_id = entries[0]["id"]

    fixture.server.status = 200
    fixture.server.reset_requests()
    case.set_dpkg({})
    result = case.finalize(
        "tx-history-uninstall", action="uninstall", package="history-pkg",
        previous_installed=True, previous_version="1.0.0",
    )
    check(result.rc == 0, "uninstall finalize failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "uninstall finalize must not trigger queued report delivery")
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["id"] == history_id and
          entries[0]["attempts"] == 1,
          "uninstall must not delete or retry existing pending item")

    case.set_dpkg({"history-pkg": "1.0.0"})
    result = case.finalize(
        "tx-history-failed", action="install", package="history-pkg", expected="1.2.0",
        app_snapshot=case.app_snapshot(package="history-pkg", version="1.2.0"),
    )
    check(result.rc != 0, "mismatched finalize should fail")
    check(fixture.server.request_count() == 0,
          "failed finalize must not trigger queued report delivery")
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["id"] == history_id and
          entries[0]["attempts"] == 1,
          "failed finalize must not delete or retry existing pending item")

    case.set_dpkg({})
    result = case.finalize(
        "tx-history-rollback", action="install", package="history-pkg",
        expected="1.2.0",
        extra={
            "repair_requested": True,
            "repair_completed": True,
            "repair_outcome": "rolled_back",
        },
    )
    check(result.rc == 0, "rollback finalize failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "rollback finalize must not trigger queued report delivery")
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["id"] == history_id,
          "rollback must preserve existing pending item")

    result = case.run(["--summary"])
    check(result.rc == 0, "summary after historical queue failed: " + result.output)
    check(fixture.server.request_count() == 1,
          "summary should backfill the preserved historical item")
    validate_request(fixture.server.requests[0], HASH_A, "history-pkg")
    check(case.queue_entries() == [], "historical item should clear after delivery")
    check((HASH_A, "history-pkg") in fixture.server.unique_keys,
          "backfilled historical item must reach server unique set")


def ui_retry_case(fixture, harness):
    case = fixture.case("ui-retry")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    attempt_lock = threading.Lock()
    statuses = []

    def flaky_status(method, path, body):
        with attempt_lock:
            statuses.append(statuses[-1] + 1 if statuses else 1)
            return 500 if len(statuses) == 1 else 200

    fixture.server.status = flaky_status
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "1"
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    case.set_dpkg({"ui-retry-pkg": "1.0.0"})
    case.write_pending("tx-ui-retry", action="install", app_id="app-id",
                       package="ui-retry-pkg", expected="1.0.0",
                       app_snapshot=case.app_snapshot(package="ui-retry-pkg",
                                                      version="1.0.0"))
    result = case.run_binary(
        harness,
        ["--ui-retry-finalize", "--finalize-package", "install", "app-id",
         "tx-ui-retry"],
        timeout=20,
    )
    check(result.rc == 0,
          "UI auto-retry harness failed: " + result.output)
    check(fixture.server.request_count("ui-retry-pkg") == 2,
          "UI worker must retry once after backoff without any refresh, got {}".format(
              fixture.server.request_count("ui-retry-pkg")))
    sent_interval = (fixture.server.requests[-1]["received_at"] -
                     fixture.server.requests[0]["received_at"])
    check(sent_interval >= 1.0,
          "UI worker retried after {:.3f}s, before the full 1s backoff".format(
              sent_interval))
    check(result.elapsed >= 0.8,
          "UI worker retried before the backoff deadline elapsed ({}s)".format(
              result.elapsed))
    check(result.elapsed < 10.0,
          "UI worker auto retry took too long: {:.2f}s".format(result.elapsed))
    check(fixture.server.requests[0]["response_status"] == 500 and
          fixture.server.requests[-1]["response_status"] == 200,
          "expected one failed attempt followed by success")
    validate_request(fixture.server.requests[-1], HASH_A, "ui-retry-pkg")
    check(case.queue_entries() == [],
          "UI worker must clear queue after auto retry succeeds")
    check(fixture.server.unique_keys == {(HASH_A, "ui-retry-pkg")},
          "UI auto retry should produce one server unique key")


def ui_drain_case(fixture, harness):
    case = fixture.case("ui-drain")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    endpoint = fixture.server.url()
    packages = ["ui-drain-pkg-{}".format(index) for index in range(5)]
    entries = [
        {
            "id": "ui-drain-{}".format(index),
            "device_hash": HASH_A,
            "package": package,
            "endpoint": endpoint,
            "attempts": 0,
            "next_attempt_at": 0,
        }
        for index, package in enumerate(packages)
    ]
    write_json(case.queue_path(), {"schema_version": 1, "entries": entries})
    result = case.run_binary(
        harness, ["--ui-auto-drain", str(case.state)], timeout=20
    )
    check(result.rc == 0, "UI auto-drain harness failed: " + result.output)
    check(fixture.server.request_count() == 5,
          "UI worker must drain more than one batch without a refresh, got {}".format(
              fixture.server.request_count()))
    check(case.queue_entries() == [],
          "UI worker must clear all queued entries")
    seen = set()
    for record in fixture.server.requests:
        parsed = json.loads(record["body"].decode("utf-8"))
        package = parsed["package"]
        validate_request(record, HASH_A, package)
        seen.add(package)
    check(seen == set(packages), "UI auto drain delivered wrong packages")
    check(fixture.server.unique_keys == {(HASH_A, package) for package in packages},
          "UI auto drain unique key mismatch")


def queue_entry(entry_id, package, endpoint, attempts=0, next_attempt_at=0):
    return {
        "id": entry_id,
        "device_hash": HASH_A,
        "package": package,
        "endpoint": endpoint,
        "attempts": attempts,
        "next_attempt_at": next_attempt_at,
    }


def seed_queue(case, entries):
    write_json(case.queue_path(), {"schema_version": 1, "entries": entries})


def response_body_case(fixture):
    case = fixture.case("response-body")
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "0"
    fixture.server.unique_keys.clear()
    sizes = [16384, 16385, 128 * 1024]
    for size in sizes:
        package = "body-ok-{}".format(size)
        fixture.server.reset_requests()
        fixture.server.status = 200
        fixture.server.delay = 0.0
        fixture.server.extra_headers = {}
        fixture.server.response_body = b"x" * size
        if size > 16384:
            fixture.server.chunk_size = 8192
            fixture.server.chunk_delay = 0.005
        case.set_dpkg({package: "1.0.0"})
        queue_before = queue_log(case)
        result = case.finalize(
            "tx-body-ok-{}".format(size), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        first_records = fixture.server.snapshot_requests()
        summary = case.run(["--summary"])
        records = fixture.server.snapshot_requests()
        final_queue = queue_log(case)
        log_scenario(
            "response_body_2xx", size=size, chunked=(size > 16384),
            requests=request_log(records), queue_before=queue_before,
            queue_after=final_queue, finalize_rc=result.rc, summary_rc=summary.rc,
        )
        check(result.rc == 0, "2xx body {} install failed: {}".format(size, result.output))
        check(summary.rc == 0, "2xx body {} summary failed: {}".format(size, summary.output))
        check(len(first_records) == 1,
              "2xx body {} expected one request, got {}".format(size, len(first_records)))
        check(first_records[0]["response_status"] == 200,
              "2xx body {} expected status 200".format(size))
        check(first_records[0]["response_bytes"] == size,
              "2xx body {} mock sent wrong response size".format(size))
        check(len(records) == 1,
              "2xx body {} refresh resent request (count={})".format(size, len(records)))
        check(case.queue_entries() == [],
              "2xx body {} must clear queue after delivery: {}".format(size, final_queue))
        validate_request(records[0], HASH_A, package)

    for size in sizes:
        package = "body-422-{}".format(size)
        fixture.server.reset_requests()
        fixture.server.status = 422
        fixture.server.delay = 0.0
        fixture.server.extra_headers = {}
        fixture.server.response_body = b"y" * size
        if size > 16384:
            fixture.server.chunk_size = 8192
            fixture.server.chunk_delay = 0.005
        case.set_dpkg({package: "1.0.0"})
        queue_before = queue_log(case)
        result = case.finalize(
            "tx-body-422-{}".format(size), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        first_records = fixture.server.snapshot_requests()
        summary = case.run(["--summary"])
        records = fixture.server.snapshot_requests()
        final_queue = queue_log(case)
        log_scenario(
            "response_body_422", size=size, chunked=(size > 16384),
            requests=request_log(records), queue_before=queue_before,
            queue_after=final_queue, finalize_rc=result.rc, summary_rc=summary.rc,
        )
        check(result.rc == 0, "422 body {} install failed: {}".format(size, result.output))
        check(summary.rc == 0, "422 body {} summary failed: {}".format(size, summary.output))
        check(len(first_records) == 1,
              "422 body {} expected one request, got {}".format(size, len(first_records)))
        check(first_records[0]["response_status"] == 422,
              "422 body {} expected status 422".format(size))
        check(first_records[0]["response_bytes"] == size,
              "422 body {} mock sent wrong response size".format(size))
        check(len(records) == 1,
              "422 body {} refresh resent request (count={})".format(size, len(records)))
        check(case.queue_entries() == [],
              "422 body {} must clear queue as permanent: {}".format(size, final_queue))

    for status in (500, 429):
        package = "body-retry-{}".format(status)
        size = 128 * 1024
        case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "2"
        fixture.server.reset_requests()
        fixture.server.status = status
        fixture.server.delay = 0.0
        fixture.server.extra_headers = {}
        fixture.server.response_body = b"z" * size
        fixture.server.chunk_size = 8192
        fixture.server.chunk_delay = 0.002
        case.set_dpkg({package: "1.0.0"})
        started_wall = time.time()
        result = case.finalize(
            "tx-body-retry-{}".format(status), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        first_records = fixture.server.snapshot_requests()
        entries_after_first = case.queue_entries()
        summary_early = case.run(["--summary"])
        early_records = fixture.server.snapshot_requests()
        entries_early = case.queue_entries()
        scheduled = (entries_after_first[0]["next_attempt_at"]
                     if entries_after_first else None)
        if scheduled is not None:
            wait = max(0.0, scheduled - time.time() + 0.3)
            if wait > 0:
                time.sleep(wait)
        fixture.server.status = 200
        fixture.server.response_body = b""
        fixture.server.chunk_size = 0
        fixture.server.chunk_delay = 0.0
        summary_late = case.run(["--summary"])
        final_records = fixture.server.snapshot_requests()
        final_queue = queue_log(case)
        log_scenario(
            "response_body_retry", http_status=status, size=size,
            requests=request_log(final_records),
            requests_before_deadline=len(early_records),
            queue_after_failure=queue_log_entries(entries_after_first),
            queue_before_deadline=queue_log_entries(entries_early),
            queue_after=final_queue, finalize_rc=result.rc,
            early_summary_rc=summary_early.rc, late_summary_rc=summary_late.rc,
        )
        check(result.rc == 0, "retry body {} install failed: {}".format(status, result.output))
        check(len(first_records) == 1 and first_records[0]["response_status"] == status,
              "retry body {} first attempt mismatch".format(status))
        check(first_records[0]["response_bytes"] == size,
              "retry body {} mock sent wrong response size".format(size))
        check(len(entries_after_first) == 1 and entries_after_first[0]["attempts"] == 1,
              "retry body {} must persist attempts=1".format(status))
        check(scheduled is not None and scheduled >= int(started_wall) + 1,
              "retry body {} must persist a backoff deadline".format(status))
        check(summary_early.rc == 0, "early summary failed")
        check(len(early_records) == 1,
              "retry body {} early refresh bypassed backoff (count={})".format(
                  status, len(early_records)))
        check(len(entries_early) == 1 and entries_early[0]["attempts"] == 1 and
              entries_early[0]["next_attempt_at"] == scheduled,
              "retry body {} early refresh changed persisted schedule".format(status))
        check(summary_late.rc == 0, "late summary failed: " + summary_late.output)
        check(len(final_records) == 2,
              "retry body {} expected failure then delivery, got {}".format(
                  status, len(final_records)))
        check([record["response_status"] for record in final_records] == [status, 200],
              "retry body {} unexpected status sequence".format(status))
        check(case.queue_entries() == [],
              "retry body {} must clear after delivery: {}".format(status, final_queue))
        validate_request(final_records[-1], HASH_A, package)
        check((HASH_A, package) in fixture.server.unique_keys,
              "retry body {} must reach server unique set".format(status))
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "0"


def queue_log_entries(entries):
    return [{
        "package": entry.get("package"),
        "attempts": entry.get("attempts"),
        "next_attempt_at": entry.get("next_attempt_at"),
    } for entry in entries]


def response_body_truncated_case(fixture):
    case = fixture.case("response-body-truncated")
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "2"
    package = "body-truncated-pkg"
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fixture.server.response_body = b"t" * 1024
    fixture.server.declared_body_length = 16384
    fixture.server.chunk_size = 0
    fixture.server.chunk_delay = 0.0
    case.set_dpkg({package: "1.0.0"})
    started_wall = time.time()
    result = case.finalize(
        "tx-body-truncated", action="install", package=package,
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
    )
    first_records = fixture.server.snapshot_requests()
    entries_after_first = case.queue_entries()
    summary_early = case.run(["--summary"])
    early_records = fixture.server.snapshot_requests()
    entries_early = case.queue_entries()
    scheduled = (entries_after_first[0]["next_attempt_at"]
                 if entries_after_first else None)
    if scheduled is not None:
        wait = max(0.0, scheduled - time.time() + 0.3)
        if wait > 0:
            time.sleep(wait)
    fixture.server.response_body = b""
    fixture.server.declared_body_length = None
    summary_late = case.run(["--summary"])
    final_records = fixture.server.snapshot_requests()
    final_queue = queue_log(case)
    log_scenario(
        "response_body_truncated",
        declared_bytes=16384, sent_bytes=1024,
        requests=request_log(final_records),
        requests_before_deadline=len(early_records),
        queue_after_failure=queue_log_entries(entries_after_first),
        queue_before_deadline=queue_log_entries(entries_early),
        queue_after=final_queue,
        finalize_rc=result.rc, early_summary_rc=summary_early.rc,
        late_summary_rc=summary_late.rc,
    )
    check(result.rc == 0,
          "truncated 200 body install failed: " + result.output)
    check(len(first_records) == 1 and first_records[0]["response_status"] == 200,
          "truncated 200 body first attempt mismatch")
    check(first_records[0]["response_bytes"] == 1024,
          "truncated 200 body mock sent wrong byte count")
    check(len(entries_after_first) == 1 and
          entries_after_first[0]["attempts"] == 1,
          "truncated 200 body must still persist attempts=1 for retry")
    check(scheduled is not None and scheduled >= int(started_wall) + 1,
          "truncated 200 body must persist a backoff deadline")
    check(summary_early.rc == 0, "truncated early summary failed")
    check(len(early_records) == 1,
          "truncated 200 body early refresh bypassed backoff (count={})".format(
              len(early_records)))
    check(len(entries_early) == 1 and entries_early[0]["attempts"] == 1 and
          entries_early[0]["next_attempt_at"] == scheduled,
          "truncated 200 body early refresh changed persisted schedule")
    check(summary_late.rc == 0,
          "truncated late summary failed: " + summary_late.output)
    check(len(final_records) == 2 and
          [record["response_status"] for record in final_records] == [200, 200],
          "truncated 200 body expected failure retry then delivery")
    check(case.queue_entries() == [],
          "truncated 200 body must clear after retry delivery: {}".format(
              final_queue))
    validate_request(final_records[-1], HASH_A, package)
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "0"


def queue_integrity_case(fixture):
    case = fixture.case("queue-integrity")
    endpoint = fixture.server.url()
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    original_bytes = (json.dumps({
        "schema_version": 1,
        "entries": [queue_entry("integrity-old", "integrity-old-pkg", endpoint)],
    }) + "\n").encode("utf-8")
    write_bytes(case.queue_path(), original_bytes)
    os.chmod(case.queue_path(), 0o600)

    corrupt_bytes = b'{"schema_version":1,"entries":[\n'
    write_bytes(case.queue_path(), corrupt_bytes)
    os.chmod(case.queue_path(), 0o600)
    summary_corrupt = case.run(["--summary"])
    after_summary_corrupt = case.queue_bytes()
    case.set_dpkg({"corrupt-new-pkg": "1.0.0"})
    finalize_corrupt = case.finalize(
        "tx-corrupt-new", action="install", package="corrupt-new-pkg",
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package="corrupt-new-pkg", version="1.0.0"),
    )
    after_finalize_corrupt = case.queue_bytes()
    records_corrupt = fixture.server.snapshot_requests()
    log_scenario(
        "queue_integrity_corrupt",
        requests=request_log(records_corrupt),
        summary_rc=summary_corrupt.rc, finalize_rc=finalize_corrupt.rc,
        queue_preserved_after_summary=(after_summary_corrupt == corrupt_bytes),
        queue_preserved_after_finalize=(after_finalize_corrupt == corrupt_bytes),
    )
    check(summary_corrupt.rc == 0, "summary with corrupt queue failed")
    check(after_summary_corrupt == corrupt_bytes,
          "corrupt queue must not be rewritten or cleared by summary")
    check(finalize_corrupt.rc == 0, "finalize with corrupt queue failed")
    check(after_finalize_corrupt == corrupt_bytes,
          "corrupt queue must not be overwritten by install record")
    check(records_corrupt == [],
          "corrupt queue must not produce requests")

    write_bytes(case.queue_path(), original_bytes)
    os.chmod(case.queue_path(), 0o600)
    fixture.server.reset_requests()
    fixture.server.status = 200
    if unreadable_file_fault_enforceable(case.queue_path()):
        os.chmod(case.queue_path(), 0o000)
        summary_unreadable = case.run(["--summary"])
        case.set_dpkg({"unreadable-new-pkg": "1.0.0"})
        finalize_unreadable = case.finalize(
            "tx-unreadable-new", action="install", package="unreadable-new-pkg",
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package="unreadable-new-pkg", version="1.0.0"),
        )
        unreadable_mode = stat.S_IMODE(os.stat(case.queue_path()).st_mode)
        os.chmod(case.queue_path(), 0o600)
        after_unreadable = case.queue_bytes()
        records_unreadable = fixture.server.snapshot_requests()
        log_scenario(
            "queue_integrity_unreadable",
            requests=request_log(records_unreadable),
            summary_rc=summary_unreadable.rc, finalize_rc=finalize_unreadable.rc,
            mode_preserved=oct(unreadable_mode),
            queue_preserved=(after_unreadable == original_bytes),
        )
        check(summary_unreadable.rc == 0, "summary with unreadable queue failed")
        check(finalize_unreadable.rc == 0, "finalize with unreadable queue failed")
        check(unreadable_mode == 0o000,
              "unreadable queue must not be replaced by a new file")
        check(after_unreadable == original_bytes,
              "unreadable queue must preserve existing queued data")
        check(records_unreadable == [],
              "unreadable queue must not produce requests")
    else:
        print("queue_integrity_unreadable skipped: mode 000 unreadable-file "
              "permission fault cannot be enforced for uid {}".format(os.geteuid()))
        log_scenario(
            "queue_integrity_unreadable",
            skipped="unreadable_permission_fault_not_enforceable",
            uid=os.geteuid(),
        )

    summary_recover = case.run(["--summary"])
    recover_records = fixture.server.snapshot_requests()
    log_scenario(
        "queue_integrity_recover",
        requests=request_log(recover_records),
        summary_rc=summary_recover.rc, queue_after=queue_log(case),
    )
    check(summary_recover.rc == 0, "summary after queue restore failed")
    check(len(recover_records) == 1, "restored queue should deliver once")
    validate_request(recover_records[0], HASH_A, "integrity-old-pkg")
    check(case.queue_entries() == [], "restored queue should clear after delivery")


def cleanup_fault(fault):
    if fault is None:
        return
    if hasattr(fault, "release"):
        fault.release()
    else:
        fault.restore()


def install_first_request_fault(fixture, case, fault_kind, hold_seconds):
    if fault_kind == "lock":
        fault = QueueLockFault(case.state / "install-reports.lock")
    else:
        fault = ReadOnlyDirFault(case.state)
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
        if fault_kind == "lock":
            fault.acquire()
            fault.schedule_release(hold_seconds)
        else:
            fault.make_readonly()
            fault.schedule_restore(hold_seconds)

    fixture.server.before_response = hook
    return fault


def ui_fault_terminal_case(fixture, harness, fault_kind, status):
    name = "ui-fault-{}-{}".format(fault_kind, status)
    case = fixture.case(name)
    if fault_kind == "write" and not readonly_directory_fault_enforceable(case.state):
        print("{} skipped: read-only directory permission fault cannot be "
              "enforced for uid {}".format(name, os.geteuid()))
        log_scenario(
            name, fault=fault_kind, http_status=status,
            skipped="readonly_permission_fault_not_enforceable",
            uid=os.geteuid(),
        )
        return
    endpoint = fixture.server.url()
    package = "fault-{}-{}-pkg".format(fault_kind, status)
    entry_id = "fault-{}-{}-entry".format(fault_kind, status)
    seed_queue(case, [queue_entry(entry_id, package, endpoint)])
    queue_before = queue_log(case)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = status
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = install_first_request_fault(fixture, case, fault_kind, 1.0)
    started = time.monotonic()
    process = start_harness_process(
        case, harness, ["--ui-auto-drain", str(case.state)])
    try:
        result = finish_process(process, started, timeout=20.0)
        records = fixture.server.snapshot_requests()
        final_queue = queue_log(case)
        log_scenario(
            name, http_status=status, fault=fault_kind, fault_hold_ms=1000,
            requests=request_log(records), queue_before=queue_before,
            queue_after=final_queue, harness_rc=result.rc,
            elapsed=round(result.elapsed, 3),
        )
    finally:
        cleanup_fault(fault)
    check(result.rc == 0, "{} harness failed: {}".format(name, result.output))
    check(len(records) == 1,
          "{} must send exactly one request across fault window, got {}".format(
              name, len(records)))
    check(records[0]["response_status"] == status,
          "{} response status mismatch".format(name))
    validate_request(records[0], HASH_A, package)
    check(case.queue_entries() == [],
          "{} queue must settle after fault recovery: {}".format(name, final_queue))
    check(case.queue_bytes() is not None, "{} queue file missing".format(name))


def ui_fault_retry_case(fixture, harness, fault_kind, phase):
    before_expiry = phase == "before"
    hold_seconds = 1.7 if before_expiry else 3.5
    name = "ui-fault-{}-500-{}".format(fault_kind, phase)
    case = fixture.case(name)
    if fault_kind == "write" and not readonly_directory_fault_enforceable(case.state):
        print("{} skipped: read-only directory permission fault cannot be "
              "enforced for uid {}".format(name, os.geteuid()))
        log_scenario(
            name, fault=fault_kind, phase=phase,
            skipped="readonly_permission_fault_not_enforceable",
            uid=os.geteuid(),
        )
        return
    endpoint = fixture.server.url()
    package = "fault-{}-500-pkg".format(fault_kind)
    entry_id = "fault-{}-500-entry".format(fault_kind)
    seed_queue(case, [queue_entry(entry_id, package, endpoint)])
    queue_before = queue_log(case)
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "2"
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    status_guard = threading.Lock()
    request_counter = {"value": 0}

    def status_function(method, path, body):
        with status_guard:
            request_counter["value"] += 1
            return 500 if request_counter["value"] == 1 else 200

    fixture.server.status = status_function
    if fault_kind == "lock":
        fault = QueueLockFault(case.state / "install-reports.lock")
    else:
        fault = ReadOnlyDirFault(case.state)
    guard = threading.Lock()
    observation = {"fault_applied": False, "second_snapshot": None}

    def hook(record):
        parsed = None
        try:
            parsed = json.loads(record["body"].decode("utf-8"))
        except Exception:
            parsed = None
        with guard:
            if not observation["fault_applied"]:
                observation["fault_applied"] = True
                first_request = True
            else:
                first_request = False
        if first_request:
            if fault_kind == "lock":
                fault.acquire()
                fault.schedule_release(hold_seconds)
            else:
                fault.make_readonly()
                fault.schedule_restore(hold_seconds)
            return
        if isinstance(parsed, dict) and parsed.get("package") == package:
            # Deterministic observation point: the second POST is in flight
            # and its response has not been sent yet, so the worker is waiting
            # on the HTTP response and cannot be writing the queue concurrently.
            snapshot = case.queue_entries()
            with guard:
                observation["second_snapshot"] = {
                    "entries": snapshot,
                    "read_wall": time.time(),
                }

    fixture.server.before_response = hook
    started = time.monotonic()
    process = start_harness_process(
        case, harness, ["--ui-auto-drain", str(case.state)])
    try:
        result = finish_process(process, started, timeout=20.0)
        records = fixture.server.snapshot_requests()
        final_queue = queue_log(case)
        release_wall = (
            fault.release_wall if fault_kind == "lock" else fault.restore_wall
        )
        with guard:
            second_snapshot = observation["second_snapshot"]
        snapshot_entries = (
            second_snapshot["entries"] if second_snapshot is not None else []
        )
        writeback_attempts = (
            snapshot_entries[0].get("attempts") if snapshot_entries else None
        )
        writeback_next = (
            snapshot_entries[0].get("next_attempt_at") if snapshot_entries else None
        )
        first_responded_wall = records[0]["responded_wall"] if records else None
        second_request_wall = records[1]["received_wall"] if len(records) > 1 else None
        second_after_release = None
        if second_request_wall is not None and release_wall is not None:
            second_after_release = round(second_request_wall - release_wall, 3)
        deadline_after_failure = None
        expected = None
        if writeback_next is not None and first_responded_wall is not None:
            deadline_after_failure = round(
                writeback_next - first_responded_wall, 3)
            expected = [
                round(math.ceil(first_responded_wall) + 2 - first_responded_wall, 3),
                round(math.ceil(first_responded_wall) + 3 - first_responded_wall, 3),
            ]
        log_scenario(
            name, fault=fault_kind, phase=phase, backoff_seconds=2,
            fault_hold_ms=int(round(hold_seconds * 1000)),
            requests=request_log(records), queue_before=queue_before,
            queue_snapshot_before_second_response={
                "attempts": writeback_attempts,
                "next_attempt_at": writeback_next,
            },
            deadline_after_first_failure_s=deadline_after_failure,
            expected_deadline_after_first_failure_s=expected,
            failure_to_release_s=(
                round(release_wall - first_responded_wall, 3)
                if release_wall is not None and first_responded_wall is not None
                else None
            ),
            failure_to_second_request_s=(
                round(second_request_wall - first_responded_wall, 3)
                if second_request_wall is not None and first_responded_wall is not None
                else None
            ),
            second_request_after_release_s=second_after_release,
            queue_after=final_queue, harness_rc=result.rc,
            elapsed=round(result.elapsed, 3),
        )
    finally:
        cleanup_fault(fault)
    check(result.rc == 0, "{} harness failed: {}".format(name, result.output))
    check(len(records) == 2,
          "{} expected one retryable failure then delivery, got {} requests: {}".format(
              name, len(records), request_log(records)))
    check([record["response_status"] for record in records] == [500, 200],
          "{} unexpected status sequence".format(name))
    check(second_snapshot is not None,
          "{} missing deterministic queue snapshot before second response".format(name))
    check(len(snapshot_entries) == 1 and
          snapshot_entries[0].get("package") == package,
          "{} unexpected queue snapshot before second response: {}".format(
              name, snapshot_entries))
    check(writeback_attempts == 1,
          "{} writeback must persist attempts=1 once, observed {}".format(
              name, writeback_attempts))
    check(writeback_next is not None and first_responded_wall is not None,
          "{} missing observed writeback deadline".format(name))
    expected_low = math.ceil(first_responded_wall) + 2
    expected_high = math.ceil(first_responded_wall) + 3
    check(expected_low <= writeback_next <= expected_high,
          "{} deadline {} not based on failure time {} (expected {})".format(
              name, writeback_next, first_responded_wall,
              (expected_low, expected_high)))
    check(release_wall is not None and second_request_wall is not None,
          "{} missing fault release or second request timing".format(name))
    check(second_request_wall >= release_wall - 0.001,
          "{} resent during fault window (second request {:.3f}s before release)".format(
              name, release_wall - second_request_wall))
    check(second_after_release is not None and
          second_after_release < (1.9 if before_expiry else 1.5),
          "{} retry waited {}s after fault release; deadline must use failure time".format(
              name, second_after_release))
    check(second_request_wall >= writeback_next - 0.05,
          "{} retried before persisted deadline {} at {}".format(
              name, writeback_next, second_request_wall))
    check(second_request_wall - first_responded_wall >= 1.9,
          "{} retried before the 2s backoff elapsed".format(name))
    validate_request(records[-1], HASH_A, package)
    check(case.queue_entries() == [],
          "{} queue must clear after recovery: {}".format(name, final_queue))
    check(fixture.server.unique_keys == {(HASH_A, package)},
          "{} server unique keys mismatch".format(name))


def ui_refresh_wake_case(fixture, harness):
    case = fixture.case("ui-refresh-wake")
    endpoint = fixture.server.url()
    case.env["M5APPSTORE_INSTALL_REPORT_BACKOFF_BASE_SECONDS"] = "30"
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    seed_queue(case, [queue_entry("refresh-a", "refresh-a-pkg", endpoint)])
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    status_guard = threading.Lock()

    def status_function(method, path, body):
        parsed = json.loads(body.decode("utf-8"))
        if parsed.get("package") == "refresh-a-pkg":
            with status_guard:
                count = fixture.server.request_count("refresh-a-pkg")
            return 500 if count <= 1 else 200
        return 200

    fixture.server.status = status_function
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: (len(case.queue_entries()) == 1 and
                     case.queue_entries()[0].get("attempts") == 1 and
                     fixture.server.request_count("refresh-a-pkg") == 1),
            timeout=5.0,
            message="initial 500 outcome was not persisted",
        )
        scheduled = case.queue_entries()[0]["next_attempt_at"]
        check(scheduled >= int(time.time()) + 25,
              "30s backoff deadline was not persisted")
        entries = case.queue_entries()
        entries.append(queue_entry("refresh-b", "refresh-b-pkg", endpoint))
        seed_queue(case, entries)
        wake_started = time.monotonic()
        reply = driver_command(process, "summary")
        check(reply.startswith("OK summary rc=0"), "summary command failed: " + reply)
        wait_until(
            lambda: (fixture.server.request_count("refresh-b-pkg") == 1 and
                     len(case.queue_entries()) == 1),
            timeout=3.0,
            message="manual refresh did not wake worker for the new due entry",
        )
        wake_elapsed = time.monotonic() - wake_started
        records = fixture.server.snapshot_requests()
        remaining = case.queue_entries()
        log_scenario(
            "ui_refresh_wake", requests=request_log(records),
            refresh_elapsed_s=round(wake_elapsed, 3),
            queue_after=queue_log(case),
            retained_attempts=remaining[0]["attempts"] if remaining else None,
            retained_deadline=remaining[0]["next_attempt_at"] if remaining else None,
        )
        check(fixture.server.request_count("refresh-a-pkg") == 1,
              "manual refresh bypassed 30s backoff for old entry")
        check(len(remaining) == 1 and remaining[0]["package"] == "refresh-a-pkg",
              "only the backed-off entry may remain queued")
        check(remaining[0]["attempts"] == 1 and
              remaining[0]["next_attempt_at"] == scheduled,
              "manual refresh changed the backed-off schedule")
        stop_started = time.monotonic()
        reply = driver_command(process, "shutdown")
        check(reply.startswith("OK shutdown"), "shutdown command failed: " + reply)
        stop_ms = int(reply.split("stop_ms=", 1)[1])
        check(stop_ms < 500, "worker did not wake promptly from long backoff")
        reply = driver_command(process, "quit")
        check(reply.startswith("OK quit"), "quit command failed: " + reply)
        result = finish_process(process, stop_started, timeout=5.0)
        check(result.rc == 0, "refresh wake driver failed: " + result.output)
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_refresh_locked_case(fixture, harness):
    case = fixture.case("ui-refresh-locked")
    endpoint = fixture.server.url()
    seed_queue(case, [queue_entry("refresh-locked", "refresh-locked-pkg", endpoint)])
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
            fault.acquire()

    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: fixture.server.request_count() == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="faulted response was not sent",
        )
        time.sleep(0.7)
        check(fixture.server.request_count() == 1,
              "worker resent while waiting for queue writeback lock")
        for _ in range(2):
            reply = driver_command(process, "summary")
            check(reply.startswith("OK summary rc=0"), "summary command failed: " + reply)
            time.sleep(0.2)
        check(fixture.server.request_count() == 1,
              "manual refresh resent a confirmed entry during lock contention")
        check(len(case.queue_entries()) == 1,
              "queue must stay unchanged while writeback is blocked")
        fault.release()
        flush_started = time.monotonic()
        reply = driver_command(process, "summary")
        check(reply.startswith("OK summary rc=0"), "refresh command failed: " + reply)
        wait_until(lambda: case.queue_entries() == [], timeout=3.0,
                   message="manual refresh did not trigger local writeback")
        writeback_elapsed = time.monotonic() - flush_started
        records = fixture.server.snapshot_requests()
        log_scenario(
            "ui_refresh_locked", requests=request_log(records),
            writeback_refresh_s=round(writeback_elapsed, 3),
            queue_after=queue_log(case),
        )
        check(len(records) == 1,
              "confirmed 200 must not be resent after lock release")
        validate_request(records[0], HASH_A, "refresh-locked-pkg")
        stop_started = time.monotonic()
        reply = driver_command(process, "shutdown")
        check(reply.startswith("OK shutdown"), "shutdown command failed: " + reply)
        stop_ms = int(reply.split("stop_ms=", 1)[1])
        check(stop_ms < 500, "shutdown blocked on queue lock wait")
        driver_command(process, "quit")
        result = finish_process(process, stop_started, timeout=5.0)
        check(result.rc == 0, "refresh locked driver failed: " + result.output)
    finally:
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_concurrent_add_case(fixture, harness):
    case = fixture.case("ui-concurrent-add")
    endpoint = fixture.server.url()
    seed_queue(case, [queue_entry("concurrent-old", "concurrent-old-pkg", endpoint)])
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    received_old = threading.Event()
    allow_response = threading.Event()
    guard = threading.Lock()
    first = {"value": True}
    second_guard = threading.Lock()
    second_snapshot = {"entries": None, "read_wall": None}

    def hook(record):
        parsed = None
        try:
            parsed = json.loads(record["body"].decode("utf-8"))
        except Exception:
            parsed = None
        if isinstance(parsed, dict) and parsed.get("package") == "concurrent-new-pkg":
            # The second request is in flight and its response has not been
            # sent yet; read the queue written back after the first response.
            snapshot = case.queue_entries()
            with second_guard:
                second_snapshot["entries"] = snapshot
                second_snapshot["read_wall"] = time.time()
            return
        with guard:
            if not first["value"]:
                return
            first["value"] = False
        received_old.set()
        allow_response.wait(timeout=5.0)
        fault.acquire()

    fixture.server.before_response = hook
    started = time.monotonic()
    process = start_harness_process(
        case, harness, ["--ui-auto-drain", str(case.state)])
    try:
        check(received_old.wait(timeout=5.0), "old entry request not received")
        case.set_dpkg({"concurrent-old-pkg": "1.0.0", "concurrent-new-pkg": "1.0.0"})
        finalize_new = case.finalize(
            "tx-concurrent-new", action="install", package="concurrent-new-pkg",
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package="concurrent-new-pkg", version="1.0.0"),
        )
        check(finalize_new.rc == 0,
              "concurrent new install failed: " + finalize_new.output)
        entries_after_add = case.queue_entries()
        new_ids = [entry["id"] for entry in entries_after_add
                   if entry["package"] == "concurrent-new-pkg"]
        check(len(new_ids) == 1 and new_ids[0] != "concurrent-old",
              "concurrent new entry missing from queue: {}".format(entries_after_add))
        new_id = new_ids[0]
        allow_response.set()
        wait_until(
            lambda: fixture.server.request_count() >= 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="old entry response was not sent",
        )
        time.sleep(0.75)
        check(fixture.server.request_count("concurrent-old-pkg") == 1,
              "old entry was resent during writeback contention")
        fault.release()
        wait_until(
            lambda: (fixture.server.request_count("concurrent-old-pkg") == 1 and
                     fixture.server.request_count("concurrent-new-pkg") == 1 and
                     case.queue_entries() == []),
            timeout=5.0,
            message="writeback did not merge concurrent add and auto-deliver",
        )
        result = finish_process(process, started, timeout=10.0)
        records = fixture.server.snapshot_requests()
        with second_guard:
            second_entries = second_snapshot["entries"]
        new_ids_after_writeback = (
            [entry["id"] for entry in second_entries
             if entry.get("package") == "concurrent-new-pkg"]
            if second_entries is not None else []
        )
        old_ids_after_writeback = (
            [entry["id"] for entry in second_entries
             if entry.get("package") == "concurrent-old-pkg"]
            if second_entries is not None else []
        )
        log_scenario(
            "ui_concurrent_add", requests=request_log(records),
            queue_after_add=[
                {"id": entry["id"], "package": entry["package"]}
                for entry in entries_after_add
            ],
            queue_before_second_response=[
                {"id": entry["id"], "package": entry["package"],
                 "attempts": entry.get("attempts")}
                for entry in (second_entries or [])
            ],
            new_id_preserved=(
                second_entries is not None and
                new_ids_after_writeback == [new_id]
            ),
            queue_after=queue_log(case), harness_rc=result.rc,
        )
        check(result.rc == 0, "concurrent add harness failed: " + result.output)
        check(new_id, "new entry id must be preserved")
        check(second_entries is not None,
              "missing independent queue snapshot before second response")
        check(new_ids_after_writeback == [new_id],
              "writeback queue before second response did not preserve new id: {}".format(
                  second_entries))
        check(old_ids_after_writeback == [],
              "writeback queue before second response still has old entry: {}".format(
                  second_entries))
        check(len(records) == 2,
              "expected one request per entry, got {}".format(request_log(records)))
        seen = sorted(json.loads(record["body"].decode("utf-8"))["package"]
                      for record in records)
        check(seen == ["concurrent-new-pkg", "concurrent-old-pkg"],
              "unexpected delivered packages: {}".format(seen))
        check(case.queue_entries() == [], "concurrent queue should be empty")
        check(fixture.server.unique_keys ==
              {(HASH_A, "concurrent-old-pkg"), (HASH_A, "concurrent-new-pkg")},
              "server unique keys mismatch for concurrent add")
    finally:
        allow_response.set()
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_exit_preserve_case(fixture, harness):
    case = fixture.case("ui-exit-preserve")
    endpoint = fixture.server.url()
    seed_queue(case, [queue_entry("exit-entry", "exit-pkg", endpoint)])
    queue_before = queue_log(case)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
            fault.acquire()

    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: fixture.server.request_count() == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="exit fault response was not sent",
        )
        time.sleep(0.65)
        reply = driver_command(process, "shutdown")
        check(reply.startswith("OK shutdown"), "shutdown command failed: " + reply)
        stop_ms = int(reply.split("stop_ms=", 1)[1])
        driver_command(process, "quit")
        result = finish_process(process, time.monotonic(), timeout=5.0)
        entries_after_exit = case.queue_entries()
        records_after_exit = fixture.server.snapshot_requests()
        check(stop_ms < 500, "shutdown took {} ms".format(stop_ms))
        check(len(entries_after_exit) == 1 and
              entries_after_exit[0]["id"] == "exit-entry" and
              entries_after_exit[0]["attempts"] == 0,
              "exit must preserve unpersisted entry unchanged: {}".format(
                  entries_after_exit))
        check(len(records_after_exit) == 1,
              "exit must not resend before shutdown returns")
        fault.release()
        recovery = case.run(["--summary"])
        records_final = fixture.server.snapshot_requests()
        log_scenario(
            "ui_exit_preserve", requests=request_log(records_final),
            queue_before=queue_before,
            queue_after_exit=queue_log_entries(entries_after_exit),
            stop_ms=stop_ms, recovery_rc=recovery.rc,
            queue_after=queue_log(case), harness_rc=result.rc,
        )
        check(result.rc == 0, "exit preserve driver failed: " + result.output)
        check(recovery.rc == 0, "recovery summary failed: " + recovery.output)
        check(len(records_final) == 2,
              "recovery after exit should deliver queued entry once")
        validate_request(records_final[-1], HASH_A, "exit-pkg")
        check(case.queue_entries() == [], "recovery queue should clear")
    finally:
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_corrupt_writeback_case(fixture, harness):
    case = fixture.case("ui-corrupt-writeback")
    endpoint = fixture.server.url()
    original_bytes = (json.dumps({
        "schema_version": 1,
        "entries": [queue_entry("corrupt-wb", "corrupt-wb-pkg", endpoint)],
    }) + "\n").encode("utf-8")
    write_bytes(case.queue_path(), original_bytes)
    os.chmod(case.queue_path(), 0o600)
    corrupt_bytes = b'{"schema_version":1,"entries":[\n'
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
        write_bytes(case.queue_path(), corrupt_bytes)

    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: fixture.server.request_count() == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="corrupt writeback response not sent",
        )
        time.sleep(0.6)
        during_fault = case.queue_bytes()
        check(during_fault == corrupt_bytes,
              "corrupt queue must not be treated as empty by writeback")
        check(fixture.server.request_count() == 1,
              "worker resent while queue was corrupt")
        write_bytes(case.queue_path(), original_bytes)
        os.chmod(case.queue_path(), 0o600)
        reply = driver_command(process, "summary")
        check(reply.startswith("OK summary rc=0"), "summary command failed: " + reply)
        wait_until(lambda: case.queue_entries() == [], timeout=3.0,
                   message="writeback did not recover after queue restore")
        records = fixture.server.snapshot_requests()
        log_scenario(
            "ui_corrupt_writeback", requests=request_log(records),
            corrupt_queue_preserved=(during_fault == corrupt_bytes),
            queue_after=queue_log(case),
        )
        check(len(records) == 1,
              "confirmed 200 must not be resent after corrupt queue recovery")
        validate_request(records[0], HASH_A, "corrupt-wb-pkg")
        driver_command(process, "shutdown")
        driver_command(process, "quit")
        result = finish_process(process, time.monotonic(), timeout=5.0)
        check(result.rc == 0, "corrupt writeback driver failed: " + result.output)
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_cli_summary_pending_case(fixture, harness):
    case = fixture.case("ui-cli-summary-pending")
    if not readonly_directory_fault_enforceable(case.state):
        print("ui_cli_summary_pending skipped: read-only directory permission "
              "fault cannot be enforced for uid {}".format(os.geteuid()))
        log_scenario(
            "ui_cli_summary_pending",
            skipped="readonly_permission_fault_not_enforceable",
            uid=os.geteuid(),
        )
        return
    endpoint = fixture.server.url()
    package = "cli-summary-pkg"
    seed_queue(case, [queue_entry("cli-summary-entry", package, endpoint)])
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = install_first_request_fault(fixture, case, "write", 1.5)
    started = time.monotonic()
    process = start_harness_process(
        case, harness, ["--ui-auto-drain", str(case.state)])
    try:
        wait_until(
            lambda: fixture.server.request_count() == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="pending write-back response was not sent",
        )
        time.sleep(0.4)
        before_summary = fixture.server.request_count()
        cli_summary = case.run(["--summary"], timeout=10)
        after_summary = fixture.server.request_count()
        time.sleep(0.3)
        after_summary_wait = fixture.server.request_count()
        result = finish_process(process, started, timeout=15.0)
        records = fixture.server.snapshot_requests()
        log_scenario(
            "ui_cli_summary_pending", requests=request_log(records),
            cli_summary_rc=cli_summary.rc,
            requests_before_summary=before_summary,
            requests_after_summary=after_summary,
            requests_after_summary_wait=after_summary_wait,
            queue_after=queue_log(case), harness_rc=result.rc,
        )
        check(cli_summary.rc == 0, "concurrent CLI summary failed: " + cli_summary.output)
        check(result.rc == 0, "cli summary pending harness failed: " + result.output)
        check(before_summary == 1 and after_summary == 1,
              "concurrent CLI summary resent stale queue entry ({}/{})".format(
                  before_summary, after_summary))
        check(after_summary_wait == 1,
              "pending entry was resent after concurrent summary")
        check(len(records) == 1,
              "expected one request total across pending writeback, got {}".format(
                  request_log(records)))
        validate_request(records[0], HASH_A, package)
        check(case.queue_entries() == [],
              "queue must settle after directory write recovery")
    finally:
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_state_isolation_case(fixture, harness):
    case = fixture.case("ui-state-isolation")
    endpoint = fixture.server.url()
    state_b = case.directory / "state-b"
    state_b.mkdir(parents=True, exist_ok=True)
    other_endpoint = "https://other.invalid/v1/installations"
    seed_queue(case, [
        queue_entry("iso-a-entry", "iso-a-pkg", endpoint),
        queue_entry("iso-other-endpoint", "iso-other-pkg", other_endpoint),
    ])
    write_json(state_b / "install-reports.json", {
        "schema_version": 1,
        "entries": [queue_entry("iso-a-entry", "iso-b-pkg", endpoint)],
    })
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        parsed = json.loads(record["body"].decode("utf-8"))
        if parsed.get("package") != "iso-a-pkg":
            return
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
            fault.acquire()

    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: fixture.server.request_count("iso-a-pkg") == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="state A fault response not sent",
        )
        time.sleep(0.4)
        reply = driver_command(process, "request " + str(state_b))
        check(reply.startswith("OK request"), "state B request failed: " + reply)
        wait_until(
            lambda: (
                fixture.server.request_count("iso-b-pkg") == 1 and
                (not (state_b / "install-reports.json").exists() or
                 json.loads((state_b / "install-reports.json").read_text()).get("entries") == [])
            ),
            timeout=5.0,
            message="state B was not processed independently",
        )
        entries_a_during = case.queue_entries()
        check(any(entry["id"] == "iso-a-entry" for entry in entries_a_during),
              "state A pending entry was modified while locked")
        fault.release()
        wait_until(
            lambda: (case.queue_entries() == [
                entry for entry in case.queue_entries()
                if entry["endpoint"] == other_endpoint]) and
            len(case.queue_entries()) == 1,
            timeout=4.0,
            message="state A writeback did not preserve other endpoint entry",
        )
        records = fixture.server.snapshot_requests()
        log_scenario(
            "ui_state_isolation", requests=request_log(records),
            state_a_queue_after=queue_log(case),
            state_b_queue_after=json.loads(
                (state_b / "install-reports.json").read_text()).get("entries"),
        )
        check(fixture.server.request_count("iso-a-pkg") == 1 and
              fixture.server.request_count("iso-b-pkg") == 1,
              "each state must send its own entry once")
        check(len(case.queue_entries()) == 1 and
              case.queue_entries()[0]["id"] == "iso-other-endpoint" and
              case.queue_entries()[0]["endpoint"] == other_endpoint,
              "state A merge must preserve other endpoint entry untouched")
        driver_command(process, "shutdown")
        driver_command(process, "quit")
        result = finish_process(process, time.monotonic(), timeout=5.0)
        check(result.rc == 0, "state isolation driver failed: " + result.output)
    finally:
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_replaced_record_case(fixture, harness):
    case = fixture.case("ui-replaced-record")
    endpoint = fixture.server.url()
    other_endpoint = "https://replacement.invalid/v1/installations"
    seed_queue(case, [queue_entry("shared-id", "replace-old-pkg", endpoint)])
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
            fault.acquire()

    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request")
        check(reply.startswith("OK request"), "request command failed: " + reply)
        wait_until(
            lambda: fixture.server.request_count() == 1 and
            fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=5.0,
            message="replacement fault response not sent",
        )
        time.sleep(0.4)
        replacement = queue_entry("shared-id", "replace-new-pkg", other_endpoint)
        seed_queue(case, [replacement])
        fault.release()
        time.sleep(0.5)
        records = fixture.server.snapshot_requests()
        remaining = case.queue_entries()
        log_scenario(
            "ui_replaced_record", requests=request_log(records),
            queue_after=queue_log(case),
        )
        check(len(records) == 1,
              "replaced record must not trigger another request")
        check(len(remaining) == 1 and remaining[0]["id"] == "shared-id" and
              remaining[0]["package"] == "replace-new-pkg" and
              remaining[0]["endpoint"] == other_endpoint,
              "replaced record must be preserved untouched: {}".format(remaining))
        reply = driver_command(process, "shutdown")
        check(reply.startswith("OK shutdown"), "shutdown failed: " + reply)
        reply = driver_command(process, "quit")
        check(reply.startswith("OK quit"), "quit failed: " + reply)
        result = finish_process(process, time.monotonic(), timeout=5.0)
        check(result.rc == 0, "replaced record driver failed: " + result.output)
    finally:
        cleanup_fault(fault)
        if process.poll() is None:
            process.kill()
            process.communicate()


def cli_snapshot_lock_busy_case(fixture):
    case = fixture.case("cli-snapshot-lock-busy")
    endpoint = fixture.server.url()
    package = "cli-snapshot-busy-pkg"
    seed_queue(case, [queue_entry("cli-snapshot-busy-entry", package, endpoint)])
    queue_before_bytes = case.queue_bytes()
    queue_before = queue_log(case)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    fault.acquire()
    check(not lock_file_available(case.state / "install-reports.lock"),
          "snapshot busy test must hold the queue lock")
    try:
        result = case.run(["--summary"], timeout=6)
        records_during = fixture.server.snapshot_requests()
        queue_during = case.queue_bytes()
        flush_lock_available = lock_file_available(
            case.state / "install-reports.flush.lock")
        log_scenario(
            "cli_snapshot_lock_busy",
            requests=request_log(records_during),
            queue_before=queue_before, queue_after=queue_log(case),
            summary_rc=result.rc, elapsed=round(result.elapsed, 3),
            flush_lock_available=flush_lock_available,
            queue_preserved=(queue_during == queue_before_bytes),
        )
        check(result.rc == 0,
              "summary with busy snapshot lock must succeed: " + result.output)
        check(records_during == [],
              "summary must yield immediately while snapshot queue lock is busy")
        check(queue_during == queue_before_bytes,
              "queue must be preserved while snapshot queue lock is busy")
        check(result.elapsed < 3.0,
              "summary waited {:.3f}s on a busy snapshot lock".format(
                  result.elapsed))
        check(flush_lock_available,
              "flush lock must be released when snapshot lock is busy")
    finally:
        fault.release()
    recovery = case.run(["--summary"], timeout=10)
    records_after = fixture.server.snapshot_requests()
    log_scenario(
        "cli_snapshot_lock_busy_recovery",
        requests=request_log(records_after),
        summary_rc=recovery.rc, queue_after=queue_log(case),
        queue_lock_available=lock_file_available(
            case.state / "install-reports.lock"),
        flush_lock_available=lock_file_available(
            case.state / "install-reports.flush.lock"),
    )
    check(recovery.rc == 0,
          "summary after snapshot lock release failed: " + recovery.output)
    check(len(records_after) == 1,
          "queued entry should send once after snapshot lock release")
    validate_request(records_after[0], HASH_A, package)
    check(case.queue_entries() == [],
          "queue should clear after snapshot lock release delivery")
    check(lock_file_available(case.state / "install-reports.lock") and
          lock_file_available(case.state / "install-reports.flush.lock"),
          "queue and flush locks must be available after summary")


def cli_writeback_lock_release_case(fixture):
    case = fixture.case("cli-writeback-lock-release")
    endpoint = fixture.server.url()
    package = "cli-writeback-release-pkg"
    seed_queue(case, [queue_entry("cli-writeback-release-entry", package, endpoint)])
    queue_before = queue_log(case)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}
    hold_seconds = 0.8

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
        fault.acquire()
        fault.schedule_release(hold_seconds)

    fixture.server.before_response = hook
    start_wall = time.time()
    try:
        result = case.run(["--summary"], timeout=9)
        records = fixture.server.snapshot_requests()
        elapsed = result.elapsed
        flush_lock_available = lock_file_available(
            case.state / "install-reports.flush.lock")
        release_after_start = (
            fault.release_wall - start_wall
            if fault.release_wall is not None else None
        )
        log_scenario(
            "cli_writeback_lock_release",
            requests=request_log(records), queue_before=queue_before,
            queue_after=queue_log(case), summary_rc=result.rc,
            elapsed=round(elapsed, 3),
            lock_hold_s=hold_seconds,
            release_after_start_s=(
                round(release_after_start, 3)
                if release_after_start is not None else None
            ),
            flush_lock_available=flush_lock_available,
        )
        check(result.rc == 0,
              "summary with briefly held write-back lock failed: " + result.output)
        check(fault.release_wall is not None,
              "write-back lock fault was not released")
        check(len(records) == 1,
              "brief write-back contention must not resend the request")
        check(records[0]["response_status"] == 200,
              "brief write-back contention response mismatch")
        check(case.queue_entries() == [],
              "write-back should complete after lock release: {}".format(
                  queue_log(case)))
        check(elapsed < 5.0,
              "bounded write-back retry took too long: {:.3f}s".format(elapsed))
        check(elapsed >= max(0.0, hold_seconds - 0.5),
              "write-back completed before the lock was released ({:.3f}s)".format(
                  elapsed))
        check(flush_lock_available,
              "flush lock must be released after bounded write-back")
    finally:
        cleanup_fault(fault)
    after = case.run(["--summary"], timeout=10)
    records_after = fixture.server.snapshot_requests()
    log_scenario(
        "cli_writeback_lock_release_followup",
        requests=request_log(records_after),
        summary_rc=after.rc, queue_after=queue_log(case),
        queue_lock_available=lock_file_available(
            case.state / "install-reports.lock"),
        flush_lock_available=lock_file_available(
            case.state / "install-reports.flush.lock"),
    )
    check(after.rc == 0, "followup summary failed: " + after.output)
    check(len(records_after) == 1,
          "followup summary must not resend already delivered entry")
    check(case.queue_entries() == [], "queue must stay empty after followup")
    check(lock_file_available(case.state / "install-reports.lock") and
          lock_file_available(case.state / "install-reports.flush.lock"),
          "locks must be available after followup summary")


def cli_writeback_lock_timeout_case(fixture):
    case = fixture.case("cli-writeback-lock-timeout")
    endpoint = fixture.server.url()
    package = "cli-writeback-timeout-pkg"
    seed_queue(case, [queue_entry("cli-writeback-timeout-entry", package, endpoint)])
    queue_before_bytes = case.queue_bytes()
    queue_before = queue_log(case)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    fault = QueueLockFault(case.state / "install-reports.lock")
    guard = threading.Lock()
    applied = {"value": False}

    def hook(record):
        with guard:
            if applied["value"]:
                return
            applied["value"] = True
        fault.acquire()

    fixture.server.before_response = hook
    try:
        result = case.run(["--summary"], timeout=9)
        records_during = fixture.server.snapshot_requests()
        queue_during_bytes = case.queue_bytes()
        flush_lock_available = lock_file_available(
            case.state / "install-reports.flush.lock")
        log_scenario(
            "cli_writeback_lock_timeout",
            requests=request_log(records_during),
            queue_before=queue_before, queue_after=queue_log(case),
            summary_rc=result.rc, elapsed=round(result.elapsed, 3),
            queue_preserved=(queue_during_bytes == queue_before_bytes),
            flush_lock_available=flush_lock_available,
        )
        check(result.rc == 0,
              "summary with long write-back lock must still succeed: " + result.output)
        check(len(records_during) == 1,
              "held write-back lock must not cause request resend")
        check(records_during[0]["response_status"] == 200,
              "timeout write-back request status mismatch")
        check(queue_during_bytes == queue_before_bytes,
              "timed-out write-back must preserve the original queue")
        check(result.elapsed < 8.5,
              "summary blocked beyond budget on write-back lock: {:.3f}s".format(
                  result.elapsed))
        check(result.elapsed >= 4.5,
              "summary gave up before bounded write-back retry budget: {:.3f}s".format(
                  result.elapsed))
        check(flush_lock_available,
              "flush lock must be released when write-back times out")
        check(not lock_file_available(case.state / "install-reports.lock"),
              "test fault should still hold queue lock before recovery")
    finally:
        cleanup_fault(fault)
    recovery = case.run(["--summary"], timeout=10)
    records_after = fixture.server.snapshot_requests()
    log_scenario(
        "cli_writeback_lock_timeout_recovery",
        requests=request_log(records_after),
        summary_rc=recovery.rc, queue_after=queue_log(case),
        queue_lock_available=lock_file_available(
            case.state / "install-reports.lock"),
        flush_lock_available=lock_file_available(
            case.state / "install-reports.flush.lock"),
    )
    check(recovery.rc == 0,
          "recovery summary after lock release failed: " + recovery.output)
    check(len(records_after) == 2,
          "recovery summary should deliver preserved entry once, got {}".format(
              len(records_after)))
    validate_request(records_after[-1], HASH_A, package)
    check(case.queue_entries() == [],
          "queue should clear after recovery delivery")
    check(lock_file_available(case.state / "install-reports.lock") and
          lock_file_available(case.state / "install-reports.flush.lock"),
          "locks must be available after recovery summary")


def cli_first_enqueue_finalize_lock_case(fixture):
    case = fixture.case("cli-first-enqueue-finalize-lock")
    endpoint_other = "https://other.invalid/v1/installations"
    package = "finalize-lock-pkg"
    seed_queue(case, [queue_entry("main-sentinel", "main-sentinel-pkg",
                                  endpoint_other)])
    queue_before_bytes = case.queue_bytes()
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({package: "1.0.0"})
    fault = QueueLockFault(case.state / "install-reports.lock")
    fault.acquire()
    try:
        check(not lock_file_available(case.state / "install-reports.lock"),
              "finalize lock fault must be held")
        result = case.finalize(
            "tx-cli-finalize-lock", action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        lock_still_held = not lock_file_available(
            case.state / "install-reports.lock")
        queue_during = case.queue_bytes()
        staged = staged_entries(case)
        records_during = fixture.server.snapshot_requests()
        log_scenario(
            "cli_first_enqueue_finalize_lock",
            requests=request_log(records_during),
            finalize_rc=result.rc, elapsed=round(result.elapsed, 3),
            lock_still_held=lock_still_held,
            queue_preserved=(queue_during == queue_before_bytes),
            staged_files=len(staged), queue_after=queue_log(case),
        )
        check(result.rc == 0,
              "finalize with busy queue lock failed: " + result.output)
        check("PACKAGE_RESULT\tinstall\tapp-id\t{}\t1.0.0".format(package) in result.output,
              "finalize must report package success")
        check(result.elapsed < 1.5,
              "finalize blocked on queue lock: {:.3f}s".format(result.elapsed))
        check(lock_still_held,
              "finalize must return before the queue lock is released")
        check(not case.pending_path().exists(),
              "finalize must complete pending transaction state")
        check("app-id" in case.installed(), "finalize must record installed state")
        check(queue_during == queue_before_bytes,
              "queue lock fallback must not modify the main queue")
        check(records_during == [], "busy queue lock must not send requests")
        check(len(staged) == 1,
              "busy queue lock must stage exactly one event, got {}".format(
                  len(staged)))
        staged_path, staged_entry = staged[0]
        check_staged_entry(staged_path, staged_entry, package,
                           fixture.server.url())
        check(not any(leak in staged_path.read_text(encoding="utf-8")
                      for leak in SERIAL_LEAKS),
              "staged fallback must never persist the raw serial")
    finally:
        cleanup_fault(fault)
    recovery = case.run(["--summary"], timeout=10)
    records_after = fixture.server.snapshot_requests()
    queue_after = case.queue_entries()
    log_scenario(
        "cli_first_enqueue_finalize_lock_recovery",
        requests=request_log(records_after),
        summary_rc=recovery.rc, queue_after=queue_log(case),
        staged_files=len(staged_files(case)),
        queue_lock_available=lock_file_available(
            case.state / "install-reports.lock"),
        flush_lock_available=lock_file_available(
            case.state / "install-reports.flush.lock"),
    )
    check(recovery.rc == 0,
          "summary after finalize lock release failed: " + recovery.output)
    check(len(records_after) == 1,
          "staged event must be delivered once after restart, got {}".format(
              len(records_after)))
    validate_request(records_after[0], HASH_A, package)
    check(len(queue_after) == 1 and queue_after[0]["id"] == "main-sentinel" and
          queue_after[0]["endpoint"] == endpoint_other,
          "main queue sentinel must remain untouched: {}".format(queue_after))
    check(staged_files(case) == [], "merged staged files must be removed")
    followup = case.run(["--summary"], timeout=10)
    check(followup.rc == 0, "follow-up summary failed: " + followup.output)
    check(fixture.server.request_count() == 1,
          "recovery must not send extra requests")
    check(len(case.queue_entries()) == 1 and
          case.queue_entries()[0]["id"] == "main-sentinel",
          "follow-up summary must not alter preserved entries")


def cli_first_enqueue_summary_lock_case(fixture):
    case = fixture.case("cli-first-enqueue-summary-lock")
    endpoint_other = "https://other.invalid/v1/installations"
    package = "summary-lock-pkg"
    seed_queue(case, [queue_entry("main-sentinel", "main-sentinel-pkg",
                                  endpoint_other)])
    queue_before_bytes = case.queue_bytes()
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({package: "1.0.0"})
    case.write_pending(
        "tx-cli-summary-lock", action="install", package=package,
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
    )
    fault = QueueLockFault(case.state / "install-reports.lock")
    fault.acquire()
    try:
        check(not lock_file_available(case.state / "install-reports.lock"),
              "summary lock fault must be held")
        result = case.run(["--summary"], timeout=8)
        lock_still_held = not lock_file_available(
            case.state / "install-reports.lock")
        queue_during = case.queue_bytes()
        staged = staged_entries(case)
        records_during = fixture.server.snapshot_requests()
        log_scenario(
            "cli_first_enqueue_summary_lock",
            requests=request_log(records_during),
            summary_rc=result.rc, elapsed=round(result.elapsed, 3),
            lock_still_held=lock_still_held,
            queue_preserved=(queue_during == queue_before_bytes),
            staged_files=len(staged), queue_after=queue_log(case),
        )
        check(result.rc == 0,
              "summary reconciliation with busy queue lock failed: " + result.output)
        check(result.elapsed < 1.5,
              "summary blocked on queue lock: {:.3f}s".format(result.elapsed))
        check(lock_still_held,
              "summary must return before the queue lock is released")
        check(not case.pending_path().exists(),
              "summary must settle the completed pending transaction")
        check("app-id" in case.installed(),
              "summary reconciliation must record installed state")
        check(queue_during == queue_before_bytes,
              "queue lock fallback must not modify the main queue")
        check(records_during == [], "busy queue lock must not send requests")
        check(len(staged) == 1,
              "summary reconciliation must stage exactly one event, got {}".format(
                  len(staged)))
        staged_path, staged_entry = staged[0]
        check_staged_entry(staged_path, staged_entry, package,
                           fixture.server.url())
    finally:
        cleanup_fault(fault)
    recovery = case.run(["--summary"], timeout=10)
    records_after = fixture.server.snapshot_requests()
    log_scenario(
        "cli_first_enqueue_summary_lock_recovery",
        requests=request_log(records_after),
        summary_rc=recovery.rc, queue_after=queue_log(case),
        staged_files=len(staged_files(case)),
        queue_lock_available=lock_file_available(
            case.state / "install-reports.lock"),
        flush_lock_available=lock_file_available(
            case.state / "install-reports.flush.lock"),
    )
    check(recovery.rc == 0,
          "summary after lock release failed: " + recovery.output)
    check(len(records_after) == 1,
          "staged reconciled event must be delivered once, got {}".format(
              len(records_after)))
    validate_request(records_after[0], HASH_A, package)
    queue_after = case.queue_entries()
    check(len(queue_after) == 1 and queue_after[0]["id"] == "main-sentinel" and
          queue_after[0]["endpoint"] == endpoint_other,
          "main queue sentinel must remain untouched: {}".format(queue_after))
    check(staged_files(case) == [], "merged staged files must be removed")
    followup = case.run(["--summary"], timeout=10)
    check(followup.rc == 0, "follow-up summary failed: " + followup.output)
    check(fixture.server.request_count() == 1,
          "recovery must not send extra requests")


def first_enqueue_merge_case(fixture):
    case = fixture.case("first-enqueue-merge")
    endpoint_a = fixture.server.url()
    server_b = MockServer(fixture.server_cert, fixture.server_key)
    endpoint_b = server_b.url()
    try:
        fixture.server.reset_requests()
        fixture.server.unique_keys.clear()
        fixture.server.status = 200
        fixture.server.delay = 0.0
        fixture.server.extra_headers = {}
        server_b.status = 200
        server_b.delay = 0.0
        server_b.reset_requests()
        server_b.unique_keys.clear()
        backed_off_deadline = int(time.time()) + 3600
        seed_queue(case, [
            queue_entry("main-backoff", "merge-backoff-pkg", endpoint_a,
                        attempts=2, next_attempt_at=backed_off_deadline),
            queue_entry("main-old-b", "merge-old-b-pkg", endpoint_b,
                        attempts=1, next_attempt_at=0),
        ])
        queue_before_bytes = case.queue_bytes()
        operations = [
            ("tx-merge-1", "merge-backoff-pkg", None),
            ("tx-merge-2", "merge-new-a", None),
            ("tx-merge-3", "merge-new-a", None),
            ("tx-merge-4", "merge-new-b", None),
            ("tx-merge-5", "merge-endpoint-b-new", endpoint_b),
        ]
        fault = QueueLockFault(case.state / "install-reports.lock")
        fault.acquire()
        durations = []
        try:
            for tx, package, bound_endpoint in operations:
                case.set_dpkg({package: "1.0.0"})
                extra_env = (
                    {"M5APPSTORE_INSTALL_REPORT_URL": endpoint_b}
                    if bound_endpoint else None
                )
                result = case.finalize(
                    tx, action="install", package=package, expected="1.0.0",
                    app_snapshot=case.app_snapshot(package=package,
                                                   version="1.0.0"),
                    extra_env=extra_env,
                )
                durations.append(round(result.elapsed, 3))
                check(result.rc == 0,
                      "finalize {} failed: {}".format(package, result.output))
                check(result.elapsed < 1.5,
                      "finalize {} blocked on lock: {:.3f}s".format(
                          package, result.elapsed))
                check(not lock_file_available(
                    case.state / "install-reports.lock"),
                      "finalize must return before lock release")
                check(case.queue_bytes() == queue_before_bytes,
                      "main queue must stay unchanged while lock is held")
            check(fixture.server.request_count() == 0 and
                  server_b.request_count() == 0,
                  "no network requests allowed while queue lock is held")
            staged = staged_entries(case)
            check(len(staged) == 5,
                  "each busy-lock finalize must stage one file, got {}".format(
                      len(staged)))
            ids = [entry["id"] for _, entry in staged]
            check(len(set(ids)) == 5, "staged event ids must be unique")
            expected_counts = {
                ("merge-backoff-pkg", endpoint_a): 1,
                ("merge-new-a", endpoint_a): 2,
                ("merge-new-b", endpoint_a): 1,
                ("merge-endpoint-b-new", endpoint_b): 1,
            }
            seen_counts = {}
            staged_ids = {}
            for path, entry in staged:
                key = (entry["package"], entry["endpoint"])
                seen_counts[key] = seen_counts.get(key, 0) + 1
                staged_ids.setdefault(entry["package"], []).append(entry["id"])
                check_staged_entry(path, entry, entry["package"],
                                   entry["endpoint"])
            check(seen_counts == expected_counts,
                  "staged package/endpoint distribution mismatch: {}".format(
                      seen_counts))
            log_scenario(
                "first_enqueue_merge_staged",
                finalize_elapsed=durations,
                staged_files=len(staged),
                staged_modes=sorted(
                    stat.S_IMODE(path.stat().st_mode) for path, _ in staged),
                main_queue_preserved=(case.queue_bytes() == queue_before_bytes),
                requests=0,
            )
        finally:
            cleanup_fault(fault)
        summary_a = case.run(["--summary"], timeout=10)
        records_a = fixture.server.snapshot_requests()
        queue_after_a = case.queue_entries()
        log_scenario(
            "first_enqueue_merge_endpoint_a",
            requests=request_log(records_a),
            summary_rc=summary_a.rc, queue_after=queue_log(case),
            staged_files=len(staged_files(case)),
            server_b_requests=server_b.request_count(),
        )
        check(summary_a.rc == 0,
              "merge summary on endpoint A failed: " + summary_a.output)
        check(server_b.request_count() == 0,
              "endpoint B entries must not be sent to endpoint A")
        check(len(records_a) == 2,
              "only the two new due endpoint A entries may be sent, got {}".format(
                  request_log(records_a)))
        sent_a = sorted(json.loads(record["body"].decode("utf-8"))["package"]
                        for record in records_a)
        check(sent_a == ["merge-new-a", "merge-new-b"],
              "unexpected endpoint A deliveries: {}".format(sent_a))
        for record in records_a:
            parsed = json.loads(record["body"].decode("utf-8"))
            validate_request(record, HASH_A, parsed["package"])
        check(staged_files(case) == [],
              "all merged/deduped staged files must be removed")
        by_id = {entry["id"]: entry for entry in queue_after_a}
        check(len(queue_after_a) == 3 and set(by_id) == {
            "main-backoff", "main-old-b",
            staged_ids["merge-endpoint-b-new"][0],
        }, "merged main queue contains unexpected entries: {}".format(
            queue_after_a))
        backoff = by_id["main-backoff"]
        check(backoff["package"] == "merge-backoff-pkg" and
              backoff["endpoint"] == endpoint_a and
              backoff["attempts"] == 2 and
              backoff["next_attempt_at"] == backed_off_deadline,
              "existing backed-off record must keep id/attempts/deadline: {}".format(
                  backoff))
        old_b = by_id["main-old-b"]
        check(old_b["package"] == "merge-old-b-pkg" and
              old_b["endpoint"] == endpoint_b and
              old_b["attempts"] == 1 and old_b["next_attempt_at"] == 0,
              "existing endpoint B record must be preserved: {}".format(old_b))
        new_b_entry = by_id[staged_ids["merge-endpoint-b-new"][0]]
        check(new_b_entry["package"] == "merge-endpoint-b-new" and
              new_b_entry["endpoint"] == endpoint_b and
              new_b_entry["attempts"] == 0 and
              new_b_entry["next_attempt_at"] == 0,
              "staged endpoint B event must merge once and stay bound")
        check(fixture.server.unique_keys ==
              {(HASH_A, "merge-new-a"), (HASH_A, "merge-new-b")},
              "endpoint A unique keys mismatch")

        summary_b = case.run(
            ["--summary"], extra_env={"M5APPSTORE_INSTALL_REPORT_URL": endpoint_b},
            timeout=10)
        records_b = server_b.snapshot_requests()
        queue_after_b = case.queue_entries()
        log_scenario(
            "first_enqueue_merge_endpoint_b",
            requests=request_log(records_b),
            summary_rc=summary_b.rc, queue_after=queue_log(case),
            staged_files=len(staged_files(case)),
            server_a_requests=fixture.server.request_count(),
        )
        check(summary_b.rc == 0,
              "merge summary on endpoint B failed: " + summary_b.output)
        check(len(records_b) == 2,
              "endpoint B should deliver its two entries, got {}".format(
                  request_log(records_b)))
        sent_b = sorted(json.loads(record["body"].decode("utf-8"))["package"]
                        for record in records_b)
        check(sent_b == ["merge-endpoint-b-new", "merge-old-b-pkg"],
              "unexpected endpoint B deliveries: {}".format(sent_b))
        for record in records_b:
            parsed = json.loads(record["body"].decode("utf-8"))
            validate_request(record, HASH_A, parsed["package"])
        check(fixture.server.request_count() == 2,
              "endpoint B summary must not resend endpoint A entries")
        check(len(queue_after_b) == 1 and
              queue_after_b[0]["id"] == "main-backoff" and
              queue_after_b[0]["attempts"] == 2 and
              queue_after_b[0]["next_attempt_at"] == backed_off_deadline,
              "only the backed-off endpoint A entry may remain: {}".format(
                  queue_after_b))
        check(staged_files(case) == [], "staged directory must stay clear")
        final_summary = case.run(["--summary"], timeout=10)
        check(final_summary.rc == 0,
              "final no-op summary failed: " + final_summary.output)
        check(fixture.server.request_count() == 2 and
              server_b.request_count() == 2,
              "no extra requests expected across final summary")
        check(len(case.queue_entries()) == 1 and
              case.queue_entries()[0]["id"] == "main-backoff",
              "backed-off entry must remain untouched")
    finally:
        server_b.close()


def ui_first_enqueue_exit_case(fixture, harness):
    case = fixture.case("ui-first-enqueue-exit")
    endpoint = fixture.server.url()
    package = "ui-lock-exit-pkg"
    check(not case.queue_path().exists(),
          "UI exit case must start without a main queue file")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({package: "1.0.0"})
    case.write_pending(
        "tx-ui-lock-exit", action="install", package=package,
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
    )
    fault = QueueLockFault(case.state / "install-reports.lock")
    fault.acquire()
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(
            process, "finalize install app-id tx-ui-lock-exit", timeout=6.0)
        fields = parse_reply_fields(reply)
        lock_still_held = not lock_file_available(
            case.state / "install-reports.lock")
        staged = staged_entries(case)
        log_scenario(
            "ui_first_enqueue_exit_finalize",
            reply=reply, lock_still_held=lock_still_held,
            staged_files=len(staged),
            requests=fixture.server.request_count(package),
            queue_file_exists=case.queue_path().exists(),
        )
        check(reply.startswith("OK finalize rc=0 result=1 "),
              "UI finalize with busy lock failed: " + reply)
        check(int(fields.get("elapsed_ms", "999999")) < 1500,
              "UI finalize blocked on queue lock: " + reply)
        check(lock_still_held,
              "UI finalize must return before the queue lock is released")
        check(not case.pending_path().exists(),
              "UI finalize must finish pending transaction state")
        check("app-id" in case.installed(),
              "UI finalize must record installed state")
        check(not case.queue_path().exists(),
              "busy lock fallback must not create or modify main queue")
        check(len(staged) == 1,
              "UI finalize must stage one event while lock is busy")
        check_staged_entry(staged[0][0], staged[0][1], package, endpoint)
        check(fixture.server.request_count() == 0,
              "UI finalize must not send while queue lock is held")
        reply = driver_command(process, "shutdown", timeout=5.0)
        fields = parse_reply_fields(reply)
        check(reply.startswith("OK shutdown "), "shutdown failed: " + reply)
        check(int(fields.get("stop_ms", "999999")) < 500,
              "UI did not exit promptly while lock held: " + reply)
        check(not lock_file_available(case.state / "install-reports.lock"),
              "lock must still be held during UI shutdown")
        reply = driver_command(process, "quit", timeout=5.0)
        check(reply.startswith("OK quit"), "quit failed: " + reply)
        result = finish_process(process, time.monotonic(), timeout=5.0)
        log_scenario(
            "ui_first_enqueue_exit_done",
            harness_rc=result.rc, staged_files=len(staged_files(case)),
            requests=fixture.server.request_count(),
        )
        check(result.rc == 0, "UI exit driver failed: " + result.output)
        check(len(staged_files(case)) == 1,
              "staged event must survive UI exit while lock is held")
        check(fixture.server.request_count() == 0,
              "UI exit must not send while lock is held")
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()
        cleanup_fault(fault)
    recovery = case.run(["--summary"], timeout=10)
    records = fixture.server.snapshot_requests()
    log_scenario(
        "ui_first_enqueue_exit_recovery",
        requests=request_log(records), summary_rc=recovery.rc,
        queue_after=queue_log(case), staged_files=len(staged_files(case)),
    )
    check(recovery.rc == 0,
          "summary after UI exit lock release failed: " + recovery.output)
    check(len(records) == 1,
          "staged UI event must be delivered once after restart, got {}".format(
              len(records)))
    validate_request(records[0], HASH_A, package)
    check(case.queue_entries() == [], "queue must clear after UI recovery")
    check(staged_files(case) == [], "staged files must clear after recovery")


def ui_first_enqueue_auto_case(fixture, harness):
    case = fixture.case("ui-first-enqueue-auto")
    endpoint = fixture.server.url()
    package = "ui-lock-auto-pkg"
    check(not case.queue_path().exists(),
          "UI auto case must start without a main queue file")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({package: "1.0.0"})
    case.write_pending(
        "tx-ui-lock-auto", action="install", package=package,
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
    )
    fault = QueueLockFault(case.state / "install-reports.lock")
    fault.acquire()
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(
            process, "finalize install app-id tx-ui-lock-auto", timeout=6.0)
        fields = parse_reply_fields(reply)
        lock_still_held = not lock_file_available(
            case.state / "install-reports.lock")
        staged = staged_entries(case)
        check(reply.startswith("OK finalize rc=0 result=1 "),
              "UI auto finalize failed: " + reply)
        check(int(fields.get("elapsed_ms", "999999")) < 1500,
              "UI auto finalize blocked on lock: " + reply)
        check(lock_still_held, "lock must still be held after UI finalize")
        check(not case.queue_path().exists(),
              "main queue must stay missing while lock is held")
        check(not case.pending_path().exists(),
              "UI auto finalize must complete pending transaction")
        check(len(staged) == 1, "UI auto finalize must stage one event")
        check_staged_entry(staged[0][0], staged[0][1], package, endpoint)
        check(fixture.server.request_count() == 0,
              "no request may happen while lock is held")
        fault.release()
        wait_until(
            lambda: (
                fixture.server.request_count(package) == 1 and
                staged_files(case) == [] and
                (not case.queue_path().exists() or case.queue_entries() == [])
            ),
            timeout=5.0,
            message="open UI worker did not auto-merge staged event after unlock",
        )
        auto_elapsed = time.monotonic() - fault.release_mono
        records = fixture.server.snapshot_requests()
        log_scenario(
            "ui_first_enqueue_auto",
            requests=request_log(records),
            finalize_reply=reply,
            auto_delivery_after_release_s=round(auto_elapsed, 3),
            queue_after=queue_log(case),
            staged_files=len(staged_files(case)),
        )
        check(len(records) == 1,
              "open UI worker must deliver staged event exactly once, got {}".format(
                  request_log(records)))
        validate_request(records[0], HASH_A, package)
        check(case.queue_entries() == [],
              "queue must clear after automatic UI delivery")
        check(staged_files(case) == [],
              "staged files must clear after automatic UI delivery")
        reply = driver_command(process, "shutdown", timeout=5.0)
        fields = parse_reply_fields(reply)
        check(reply.startswith("OK shutdown "), "shutdown failed: " + reply)
        check(int(fields.get("stop_ms", "999999")) < 500,
              "UI shutdown after auto delivery was slow: " + reply)
        reply = driver_command(process, "quit", timeout=5.0)
        check(reply.startswith("OK quit"), "quit failed: " + reply)
        result = finish_process(process, time.monotonic(), timeout=5.0)
        check(result.rc == 0, "UI auto driver failed: " + result.output)
        check(fixture.server.request_count() == 1,
              "open UI must not send extra requests")
    finally:
        if process.poll() is None:
            process.kill()
            process.communicate()
        cleanup_fault(fault)


def ui_first_enqueue_fault_case(fixture, harness, fault_kind):
    case = fixture.case("ui-first-enqueue-{}-fault".format(fault_kind))
    package = "ui-{}-fault-pkg".format(fault_kind)
    check(not case.queue_path().exists(),
          "fault case must start without a main queue file")
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({package: "1.0.0"})
    case.write_pending(
        "tx-ui-{}-fault".format(fault_kind), action="install", package=package,
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
    )
    lock_fault = QueueLockFault(case.state / "install-reports.lock")
    lock_fault.acquire()
    try:
        result = case.finalize(
            "tx-ui-{}-fault".format(fault_kind), action="install",
            package=package, expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"),
        )
        check(result.rc == 0,
              "fault staging finalize failed: " + result.output)
        check(result.elapsed < 1.5,
              "fault staging finalize blocked: {:.3f}s".format(result.elapsed))
        check(len(staged_files(case)) == 1,
              "fault case must stage one event before unlock")
    finally:
        cleanup_fault(lock_fault)
    target = (case.state / STAGED_DIR_NAME
              if fault_kind == "cleanup" else case.state)
    if not readonly_directory_fault_enforceable(target):
        print("ui_first_enqueue_{}_fault skipped: read-only directory "
              "permission sub-scenario cannot be enforced for target {} "
              "for uid {} (write probe did not observe PermissionError)".format(
                  fault_kind, target, os.geteuid()))
        log_scenario(
            "ui_first_enqueue_fault",
            fault=fault_kind,
            skipped="readonly_permission_fault_not_enforceable",
            target=str(target),
            uid=os.geteuid(),
        )
        return
    saved_mode = make_directory_readonly(target)
    restored = False
    process = None
    try:
        started = time.monotonic()
        process = start_harness_process(
            case, harness, ["--ui-auto-drain", str(case.state)])
        if fault_kind == "cleanup":
            wait_until(
                lambda: len(case.queue_entries()) == 1,
                timeout=3.0,
                message="cleanup fault did not merge the staged event into main queue",
            )
        time.sleep(0.8)
        records_during = fixture.server.snapshot_requests()
        staged_during = len(staged_files(case))
        queue_during = case.queue_entries()
        main_exists_during = case.queue_path().exists()
        log_scenario(
            "ui_first_enqueue_fault",
            fault=fault_kind, requests=request_log(records_during),
            staged_files=staged_during, queue_during=queue_log(case),
            main_queue_exists=main_exists_during,
        )
        check(records_during == [],
              "{} fault must not send any request during fault window".format(
                  fault_kind))
        check(staged_during == 1,
              "{} fault must keep staged file until cleanup succeeds".format(
                  fault_kind))
        if fault_kind == "cleanup":
            check(main_exists_during and len(queue_during) == 1,
                  "cleanup fault must have merged main queue once")
        else:
            check(not main_exists_during,
                  "merge fault must not create or overwrite the main queue")
        os.chmod(target, saved_mode)
        restored = True
        result = finish_process(process, started, timeout=12.0)
        records_final = fixture.server.snapshot_requests()
        log_scenario(
            "ui_first_enqueue_fault_recovery",
            fault=fault_kind, requests=request_log(records_final),
            harness_rc=result.rc, elapsed=round(result.elapsed, 3),
            queue_after=queue_log(case),
            staged_files=len(staged_files(case)),
        )
        check(result.rc == 0,
              "{} fault harness failed: {}".format(fault_kind, result.output))
        check(len(records_final) == 1,
              "{} fault recovery must send once, got {}".format(
                  fault_kind, request_log(records_final)))
        validate_request(records_final[0], HASH_A, package)
        check(case.queue_entries() == [],
              "{} fault recovery must clear main queue".format(fault_kind))
        check(staged_files(case) == [],
              "{} fault recovery must clear staged files".format(fault_kind))
    finally:
        if not restored:
            os.chmod(target, saved_mode)
        if process is not None and process.poll() is None:
            process.kill()
            process.communicate()


def leak_scan(fixture):
    for case in fixture.cases.values():
        for folder in (case.state, case.cache, case.app_root):
            if not folder.exists():
                continue
            for path in folder.rglob("*"):
                if not path.is_file():
                    continue
                try:
                    data = path.read_bytes()
                except Exception:
                    continue
                for leak in SERIAL_LEAKS:
                    check(leak.encode("ascii") not in data,
                          "raw serial leaked into state/cache file " + str(path))
    for output in ALL_OUTPUT_BYTES:
        for leak in SERIAL_LEAKS:
            check(leak.encode("ascii") not in output,
                  "raw serial leaked into backend output")


def normalize_local_serial(raw):
    if not isinstance(raw, bytes):
        raw = raw.encode("ascii", "ignore")
    trimmed = raw.strip(b" \t\r\n\v\f\x00")
    if len(trimmed) != 16:
        return None
    try:
        text = trimmed.decode("ascii").lower()
    except Exception:
        return None
    if any(ch not in "0123456789abcdef" for ch in text):
        return None
    if all(ch == "0" for ch in text):
        return None
    return text


def read_local_board_serial():
    try:
        raw = Path("/proc/device-tree/serial-number").read_bytes()
    except Exception:
        raw = None
    if raw is not None:
        normalized = normalize_local_serial(raw)
        if normalized is not None:
            return normalized
    try:
        cpuinfo = Path("/proc/cpuinfo").read_bytes().decode("utf-8", "replace")
    except Exception:
        return None
    for line in cpuinfo.splitlines():
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        if key.strip() != "Serial":
            continue
        return normalize_local_serial(value)
    return None


def default_serial_closed_loop(fixture):
    local_serial = read_local_board_serial()
    if local_serial is None:
        print("board default serial closed-loop check skipped: no valid local serial")
        return
    expected_hash = hashlib.sha256(local_serial.encode("ascii")).hexdigest()
    case = fixture.case("board-default-serial")
    case.env.pop("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", None)
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.extra_headers = {}
    case.set_dpkg({"board-default-pkg": "1.0.0"})
    result = case.finalize(
        "tx-board-default", action="install", package="board-default-pkg",
        expected="1.0.0",
        app_snapshot=case.app_snapshot(package="board-default-pkg", version="1.0.0"),
    )
    check(result.rc == 0, "board default-serial install failed")
    result = case.run(["--summary"])
    check(result.rc == 0, "board default-serial summary failed")
    check(fixture.server.request_count() == 1,
          "board default-serial report count mismatch")
    record = fixture.server.requests[0]
    check(record["method"] == "POST" and record["path"] == "/v1/installations",
          "board default-serial request target mismatch")
    check(record["headers"].get("content-type") == "application/json",
          "board default-serial content type mismatch")
    parsed = json.loads(record["body"].decode("utf-8"))
    check(set(parsed.keys()) == {"schema_version", "device_hash", "package"},
          "board default-serial payload fields mismatch")
    check(type(parsed["schema_version"]) is int and parsed["schema_version"] == 1,
          "board default-serial schema mismatch")
    check(parsed["package"] == "board-default-pkg",
          "board default-serial package mismatch")
    check(parsed["device_hash"] == expected_hash,
          "board default-serial hash closed-loop mismatch")
    check(case.queue_entries() == [], "board default-serial queue not cleared")
    leaks = [local_serial, local_serial.upper()]
    payload_bytes = record["body"]
    for leak in leaks:
        check(leak.encode("ascii") not in payload_bytes,
              "board raw serial leaked into request")
    for folder in (case.state, case.cache, case.app_root):
        for path in folder.rglob("*"):
            if not path.is_file():
                continue
            data = path.read_bytes()
            for leak in leaks:
                check(leak.encode("ascii") not in data,
                      "board raw serial leaked into state/cache")
    for output in ALL_OUTPUT_BYTES:
        for leak in leaks:
            check(leak.encode("ascii") not in output,
                  "board raw serial leaked into backend output")
    print("board default serial closed-loop check passed")


def main():
    if len(sys.argv) < 2:
        print("usage: test_install_report_e2e.py /path/to/M5CardputerZero-AppStore",
              file=sys.stderr)
        return 2
    if not Path(sys.argv[1]).is_file():
        print("install report e2e tests skipped: binary not found: " + sys.argv[1])
        return 0
    if shutil.which("openssl") is None:
        print("install report e2e tests skipped: openssl is required for test certificates")
        return 0
    check(hashlib.sha256(SERIAL_A_CLEAN.encode("ascii")).hexdigest() == HASH_A,
          "independent SHA-256 vector mismatch")
    check(hashlib.sha256(SERIAL_B_CLEAN.encode("ascii")).hexdigest() == HASH_B,
          "independent SHA-256 vector mismatch")
    fixture = Fixture(sys.argv[1])
    ui_harness = os.environ.get("APPSTORE_UI_TEST_HARNESS", "")
    selected = set()
    args = sys.argv[2:]
    index = 0
    while index < len(args):
        if args[index] == "--case" and index + 1 < len(args):
            selected.add(args[index + 1])
            index += 2
            continue
        index += 1

    def want(name):
        return not selected or name in selected

    try:
        if "--default-serial-check" in sys.argv[2:]:
            default_serial_closed_loop(fixture)
        else:
            if want("flow"):
                flow_case(fixture)
            if want("negative"):
                negative_case(fixture)
            if want("strict_package"):
                strict_package_case(fixture)
            if want("cross_device"):
                cross_device_case(fixture)
            if want("retry"):
                retry_case(fixture)
            if want("permanent"):
                permanent_case(fixture)
            if want("no_config_and_bad_serial"):
                no_config_and_bad_serial_case(fixture)
            if want("concurrent_enqueue_during_flush"):
                concurrent_enqueue_during_flush_case(fixture)
            if want("reconcile_after_exit"):
                reconcile_after_exit_case(fixture)
            if want("merge_and_resend"):
                merge_and_resend_case(fixture)
            if want("endpoint_switch"):
                endpoint_switch_case(fixture)
            if want("backoff_and_busy_slot"):
                backoff_and_busy_slot_case(fixture)
            if want("batch_cap"):
                batch_cap_case(fixture)
            if want("summary_reconcile_single_flush"):
                summary_reconcile_single_flush_case(fixture)
            if want("historical_queue_no_trigger"):
                historical_queue_no_trigger_case(fixture)
            if want("response_body"):
                response_body_case(fixture)
            if want("response_body_truncated"):
                response_body_truncated_case(fixture)
            if want("queue_integrity"):
                queue_integrity_case(fixture)
            if want("cli_snapshot_lock_busy"):
                cli_snapshot_lock_busy_case(fixture)
            if want("cli_writeback_lock_release"):
                cli_writeback_lock_release_case(fixture)
            if want("cli_writeback_lock_timeout"):
                cli_writeback_lock_timeout_case(fixture)
            if want("cli_first_enqueue_finalize_lock"):
                cli_first_enqueue_finalize_lock_case(fixture)
            if want("cli_first_enqueue_summary_lock"):
                cli_first_enqueue_summary_lock_case(fixture)
            if want("first_enqueue_merge"):
                first_enqueue_merge_case(fixture)
            ui_cases = [
                ("ui_retry", lambda: ui_retry_case(fixture, ui_harness)),
                ("ui_drain", lambda: ui_drain_case(fixture, ui_harness)),
                ("ui_fault_lock_200",
                 lambda: ui_fault_terminal_case(fixture, ui_harness, "lock", 200)),
                ("ui_fault_lock_422",
                 lambda: ui_fault_terminal_case(fixture, ui_harness, "lock", 422)),
                ("ui_fault_lock_500_before",
                 lambda: ui_fault_retry_case(fixture, ui_harness, "lock", "before")),
                ("ui_fault_lock_500_after",
                 lambda: ui_fault_retry_case(fixture, ui_harness, "lock", "after")),
                ("ui_fault_write_200",
                 lambda: ui_fault_terminal_case(fixture, ui_harness, "write", 200)),
                ("ui_fault_write_422",
                 lambda: ui_fault_terminal_case(fixture, ui_harness, "write", 422)),
                ("ui_fault_write_500_before",
                 lambda: ui_fault_retry_case(fixture, ui_harness, "write", "before")),
                ("ui_fault_write_500_after",
                 lambda: ui_fault_retry_case(fixture, ui_harness, "write", "after")),
                ("ui_refresh_wake",
                 lambda: ui_refresh_wake_case(fixture, ui_harness)),
                ("ui_refresh_locked",
                 lambda: ui_refresh_locked_case(fixture, ui_harness)),
                ("ui_concurrent_add",
                 lambda: ui_concurrent_add_case(fixture, ui_harness)),
                ("ui_exit_preserve",
                 lambda: ui_exit_preserve_case(fixture, ui_harness)),
                ("ui_corrupt_writeback",
                 lambda: ui_corrupt_writeback_case(fixture, ui_harness)),
                ("ui_cli_summary_pending",
                 lambda: ui_cli_summary_pending_case(fixture, ui_harness)),
                ("ui_state_isolation",
                 lambda: ui_state_isolation_case(fixture, ui_harness)),
                ("ui_replaced_record",
                 lambda: ui_replaced_record_case(fixture, ui_harness)),
                ("ui_first_enqueue_exit",
                 lambda: ui_first_enqueue_exit_case(fixture, ui_harness)),
                ("ui_first_enqueue_auto",
                 lambda: ui_first_enqueue_auto_case(fixture, ui_harness)),
                ("ui_first_enqueue_cleanup_fault",
                 lambda: ui_first_enqueue_fault_case(
                     fixture, ui_harness, "cleanup")),
                ("ui_first_enqueue_merge_fault",
                 lambda: ui_first_enqueue_fault_case(
                     fixture, ui_harness, "merge")),
            ]
            selected_ui = [(name, run) for name, run in ui_cases if want(name)]
            if selected_ui and ui_harness:
                for name, run in selected_ui:
                    run()
            elif selected_ui:
                print("UI worker harness cases skipped: APPSTORE_UI_TEST_HARNESS not set")
            leak_scan(fixture)
    finally:
        fixture.close()
    if "--default-serial-check" in sys.argv[2:]:
        print("install report default-serial closed-loop passed: {} checks".format(checks))
    else:
        print("install report e2e tests passed: {} checks".format(checks))
    return 0


if __name__ == "__main__":
    sys.exit(main())
