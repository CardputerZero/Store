#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

"""End-to-end tests for successful-install reporting against a local HTTPS mock."""

import email.utils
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
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


SERIAL_A_CLEAN = "00001234abcdef01"
SERIAL_A_RAW = b" 00001234ABCDEF01 \r\n\x00"
HASH_A = "1cd3d7eabbf932632fa33dad1171eb2be51dbd961ae52276e5d43e67b5253027"
SERIAL_B_CLEAN = "00000000deadbeef"
SERIAL_B_RAW = b"00000000DEADBEEF"
HASH_B = "a4eae71a9160a8ac95f477286e9d5f7bec8409a39fb7fc0c23ef55e4af014148"
OLD_HASH_A = "ebcc6132ffee6e8fc64d8e93722f796749c8234eded33fc87f6813e317add2a3"
SERIAL_HASH_PREFIX = "cardputerzero-store:device:v1:"
REPORT_UA = "CardputerZero-Store/1.0"
APP_UUID_DEMO = "a0d1f132-016d-54f3-9a46-9eda6c93fb0a"
SERIAL_LEAKS = [
    SERIAL_A_CLEAN,
    SERIAL_A_CLEAN.upper(),
    SERIAL_B_CLEAN,
    SERIAL_B_CLEAN.upper(),
]


def app_uuid_for(name):
    if name == "demo":
        return APP_UUID_DEMO
    return str(uuid.uuid5(uuid.NAMESPACE_URL,
                          "cardputerzero-appstore-test:" + name))


def app_uuid_for_package(package):
    if package == "demo-package":
        return APP_UUID_DEMO
    return app_uuid_for(package)


def is_valid_uuid_text(value):
    if not isinstance(value, str) or len(value) != 36:
        return False
    for index, ch in enumerate(value):
        if index in (8, 13, 18, 23):
            if ch != "-":
                return False
        elif ch not in "0123456789abcdef":
            return False
    hex_only = value.replace("-", "")
    return any(ch != "0" for ch in hex_only) and len(set(hex_only)) > 1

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
        self.extra_header_items = []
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
                    extra_header_items = list(outer.extra_header_items)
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
                    for name, value in extra_header_items:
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
            self.extra_header_items = []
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
        self.timer = None
        self.release_wall = None

    def acquire(self):
        with self.lock:
            if self.fd is not None:
                return
            self.path.parent.mkdir(parents=True, exist_ok=True)
            fd = os.open(str(self.path), os.O_CREAT | os.O_RDWR, 0o600)
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.fd = fd

    def schedule_release(self, delay):
        self.timer = threading.Timer(delay, self.release)
        self.timer.daemon = True
        self.timer.start()

    def release(self):
        with self.lock:
            if self.fd is None:
                return
            self.release_wall = time.time()
            fcntl.flock(self.fd, fcntl.LOCK_UN)
            os.close(self.fd)
            self.fd = None

    def cleanup(self):
        if self.timer is not None:
            self.timer.cancel()
        self.release()


class ReadOnlyDirFault:
    def __init__(self, path):
        self.path = Path(path)
        self.lock = threading.Lock()
        self.saved_mode = None
        self.timer = None
        self.restore_wall = None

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
            os.chmod(self.path, self.saved_mode)
            self.saved_mode = None
            self.restore_wall = time.time()

    def cleanup(self):
        if self.timer is not None:
            self.timer.cancel()
        self.restore()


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


def unreadable_file_fault_enforceable(path):
    path = Path(path)
    saved_mode = stat.S_IMODE(os.stat(path).st_mode)
    try:
        os.chmod(path, 0)
        try:
            fd = os.open(str(path), os.O_RDONLY)
        except PermissionError:
            return True
        except OSError:
            return False
        else:
            os.close(fd)
            return False
    finally:
        os.chmod(path, saved_mode)


def envelope(entry):
    return {"schema_version": 1, "entries": [entry]}


def write_record_atomic(path, entry):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name("." + path.name + ".testtmp")
    temporary.write_text(json.dumps(envelope(entry), indent=2) + "\n", encoding="utf-8")
    os.chmod(temporary, 0o600)
    temporary.replace(path)


def read_record(path):
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    check(isinstance(data, dict) and data.get("schema_version") == 1,
          "bad record envelope schema in {}".format(path))
    entries = data.get("entries")
    check(isinstance(entries, list) and len(entries) == 1,
          "record must contain exactly one event: {}".format(path))
    return entries[0]


def wait_for_request(server, package=None, count=1, timeout=8.0, message=None):
    wait_until(
        lambda: server.request_count(package) >= count,
        timeout=timeout,
        message=message or "expected {} request(s) for {}, got {}".format(
            count, package, server.request_count(package)),
    )


def wait_for_queue_attempts(case, package, attempts, timeout=8.0):
    def ready():
        for entry in case.queue_entries():
            if entry.get("package") == package and entry.get("attempts", 0) >= attempts:
                return True
        return False

    wait_until(
        ready,
        timeout=timeout,
        message="record {} did not reach attempts={} (records={})".format(
            package, attempts, case.queue_entries()),
    )


def wait_for_queue_empty(case, timeout=8.0):
    wait_until(
        lambda: case.record_paths() == [],
        timeout=timeout,
        message="queue did not drain: {}".format(
            [path.name for path in case.record_paths()]),
    )


def wait_for_flush_idle(case, timeout=5.0):
    wait_until(
        lambda: lock_file_available(case.state / "install-reports.flush.lock"),
        timeout=timeout,
        message="report flush lock stayed held",
    )


def wait_for_delivery(case, server, package, count=1, timeout=8.0):
    wait_for_request(server, package=package, count=count, timeout=timeout)
    wait_for_queue_empty(case, timeout=timeout)
    wait_for_flush_idle(case, timeout=timeout)


def wait_for_detached_attempt(case, server, package, attempts=1, count=1, timeout=8.0):
    wait_for_queue_attempts(case, package, attempts, timeout=timeout)
    if count > 0:
        wait_for_request(server, package=package, count=count, timeout=timeout)
    wait_for_flush_idle(case, timeout=timeout)


PRODUCTION_BACKOFF_INTERVALS = (
    30, 120, 600, 1200, 2400, 4800, 9600, 19200, 38400, 43200
)
PRODUCTION_BACKOFF_MAX = 43200


def production_backoff_bounds(attempts_after):
    base = PRODUCTION_BACKOFF_INTERVALS[
        min(max(attempts_after, 1), len(PRODUCTION_BACKOFF_INTERVALS)) - 1
    ]
    max_delay = min(base + int(base * 0.2), PRODUCTION_BACKOFF_MAX)
    return base, max_delay


def check_production_backoff_deadline(scheduled, received_wall, observed_wall,
                                      attempts_after, label):
    base, max_delay = production_backoff_bounds(attempts_after)
    check(scheduled is not None,
          "{} missing production backoff deadline".format(label))
    check(scheduled >= math.ceil(received_wall) + base,
          "{} deadline {} earlier than tier {} base {}".format(
              label, scheduled, attempts_after, base))
    check(scheduled <= math.ceil(observed_wall) + max_delay,
          "{} deadline {} beyond tier {} max delay {}".format(
              label, scheduled, attempts_after, max_delay))


def make_queue_due(case, package=None):
    for path in case.record_paths():
        entry = read_record(path)
        if package is None or entry.get("package") == package:
            entry["next_attempt_at"] = 0
            write_record_atomic(path, entry)


def diagnostics_text(case):
    path = case.state / "install-reports.diagnostics.log"
    if not path.exists():
        return ""
    return path.read_text(encoding="utf-8", errors="replace")


def queue_entry(entry_id, package, endpoint, attempts=0, next_attempt_at=0,
                device_hash=None, hash_version=1, app_uuid=None):
    if app_uuid is not None:
        entry_id = app_uuid
    entry = {
        "id": entry_id,
        "device_hash": device_hash or HASH_A,
        "package": package,
        "endpoint": endpoint,
        "attempts": attempts,
        "next_attempt_at": next_attempt_at,
    }
    if hash_version > 0:
        entry["hash_version"] = hash_version
    if app_uuid is not None:
        entry["uuid"] = app_uuid
    return entry


def write_fake_systemctl(path, log_path, extra=""):
    path = Path(path)
    path.write_text(
        "#!/bin/sh\n"
        "printf '%s\\n' \"$*\" >> '" + str(log_path) + "'\n" +
        extra +
        "exit 0\n",
        encoding="utf-8",
    )
    os.chmod(path, 0o755)
    return path


def read_lines(path):
    path = Path(path)
    if not path.exists():
        return []
    return [line for line in path.read_text(encoding="utf-8").splitlines() if line]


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
            "FAKE_DPKG_STATE": str(dpkg_state),
            "FAKE_REGISTRY": str(self.registry_file),
            "NO_PROXY": "localhost,127.0.0.1",
            "no_proxy": "localhost,127.0.0.1",
            "HTTPS_PROXY": "http://127.0.0.1:9",
            "https_proxy": "http://127.0.0.1:9",
            "HTTP_PROXY": "http://127.0.0.1:9",
            "http_proxy": "http://127.0.0.1:9",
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

    def queue_dir(self):
        return self.state / "install-reports.d"

    def rejected_dir(self):
        return self.state / "install-reports.rejected"

    def staged_dir(self):
        return self.state / "install-reports.staged"

    def record_paths(self):
        directory = self.queue_dir()
        if not directory.exists():
            return []
        files = []
        for path in directory.iterdir():
            if path.name.startswith("."):
                continue
            try:
                mode = path.lstat().st_mode
            except OSError:
                continue
            if stat.S_ISREG(mode) and path.name.endswith(".json"):
                files.append(path)
        return sorted(files)

    def queue_entries(self):
        entries = []
        for path in self.record_paths():
            try:
                entries.append(read_record(path))
            except Exception:
                continue
        return entries

    def record_for_package(self, package):
        matches = [entry for entry in self.queue_entries()
                   if entry.get("package") == package]
        return matches[0] if matches else None

    def seed_records(self, entries):
        for entry in entries:
            write_record_atomic(
                self.queue_dir() / (entry["id"] + ".json"), entry)

    def seed_legacy_queue(self, entries):
        write_json(self.state / "install-reports.json",
                   {"schema_version": 1, "entries": entries})
        os.chmod(self.state / "install-reports.json", 0o600)

    def seed_staged(self, entry_id, entry):
        directory = self.staged_dir()
        directory.mkdir(parents=True, exist_ok=True)
        path = directory / (entry_id + ".json")
        path.write_text(json.dumps(envelope(entry), indent=2) + "\n",
                        encoding="utf-8")
        os.chmod(path, 0o600)
        return path

    def rejected_paths(self):
        directory = self.rejected_dir()
        if not directory.exists():
            return []
        return sorted(path for path in directory.iterdir() if path.is_file())

    def installed(self):
        path = self.state / "installed.json"
        if not path.exists():
            return {}
        return json.loads(path.read_text(encoding="utf-8"))

    def app_snapshot(self, package="demo-package", version="1.2.0", app_uuid=None):
        snapshot_uuid = (app_uuid if app_uuid is not None
                         else app_uuid_for_package(package))
        return {
            "uuid": snapshot_uuid,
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

    def write_pending(self, tx, action="install", app_id=None,
                      package="demo-package", expected="1.2.0",
                      previous_installed=False, previous_version="",
                      helper_completed=True, app_snapshot=None, extra=None):
        if app_id is None:
            app_id = app_uuid_for_package(package)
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

    def start(self, args, extra_env=None):
        env = dict(self.env)
        if extra_env:
            env.update(extra_env)
        return subprocess.Popen(
            [str(self.fixture.binary)] + list(args),
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )

    def finalize(self, tx, action="install", app_id=None, extra_env=None, **pending_args):
        if app_id is None:
            app_id = app_uuid_for_package(
                pending_args.get("package", "demo-package"))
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


def validate_request(record, expected_hash, expected_package, expected_uuid=None):
    check(record["method"] == "POST", "report must use POST")
    check(record["path"] == "/v1/installations",
          "report path must be /v1/installations, got " + record["path"])
    headers = record["headers"]
    check(headers.get("content-type") == "application/json",
          "Content-Type must be application/json, got " +
          repr(headers.get("content-type")))
    check(headers.get("user-agent") == REPORT_UA,
          "User-Agent must be {}, got {}".format(
              REPORT_UA, repr(headers.get("user-agent"))))
    body = record["body"]
    check(isinstance(body, bytes), "body must be bytes")
    check(0 < len(body) <= 1024, "body must be UTF-8 within 1024 bytes")
    text = body.decode("utf-8")
    parsed = json.loads(text)
    check(isinstance(parsed, dict), "request body must be a JSON object")
    expected_keys = (
        {"schema_version", "device_hash", "package", "uuid"}
        if expected_uuid is not None
        else {"schema_version", "device_hash", "package"}
    )
    check(set(parsed.keys()) == expected_keys,
          "body keys mismatch: expected {}, got {}".format(
              sorted(expected_keys), repr(sorted(parsed.keys()))))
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
    if expected_uuid is not None:
        check(is_valid_uuid_text(expected_uuid),
              "test expected_uuid must be canonical UUID shape")
        check(parsed["uuid"] == expected_uuid,
              "uuid mismatch: {} != {}".format(parsed.get("uuid"), expected_uuid))
    check(text.encode("utf-8") == body, "body must be canonical UTF-8 bytes")
    for leak in SERIAL_LEAKS:
        check(leak.encode("ascii") not in body,
              "raw serial leaked into request body")
        check(leak not in record["path"], "raw serial leaked into request path")
        for name, value in record["header_items"]:
            check(leak.lower() not in value.lower(),
                  "raw serial leaked into header " + name)


def reset_server(fixture, status=200, delay=0.0):
    fixture.server.status = status
    fixture.server.delay = delay
    fixture.server.extra_headers = {}
    fixture.server.extra_header_items = []
    fixture.server.response_body = b""
    fixture.server.declared_body_length = None
    fixture.server.chunk_size = 0
    fixture.server.chunk_delay = 0.0
    fixture.server.before_response = None
    fixture.server.reset_requests()
    fixture.server.unique_keys.clear()


def flow_case(fixture):
    case = fixture.case("flow")
    reset_server(fixture, 200)
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-install", action="install", package="demo-package",
        expected="1.2.0", previous_installed=False)
    check(result.rc == 0, "install finalize failed: " + result.output)
    check("PACKAGE_RESULT\tinstall\t{}\tdemo-package\t1.2.0".format(APP_UUID_DEMO)
          in result.output,
          "install result missing: " + result.output)
    check(not case.pending_path().exists(), "pending must be removed after success")
    check(APP_UUID_DEMO in case.installed(),
          "installed record must be written")
    check(not (case.state / "install-reports.json").exists(),
          "new storage must not create an aggregate install-reports.json mirror")
    wait_for_delivery(case, fixture.server, "demo-package")
    check(case.record_paths() == [], "per-record queue must empty after delivery")
    check(fixture.server.request_count() == 1,
          "install should send exactly one report, got {}".format(
              fixture.server.request_count()))
    validate_request(fixture.server.requests[0], HASH_A, "demo-package",
                     APP_UUID_DEMO)
    check(fixture.server.unique_keys == {(HASH_A, "demo-package")},
          "server unique pair mismatch")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary failed: " + result.output)
    check(fixture.server.request_count() == 1,
          "refresh must not resend delivered report")

    result = case.finalize(
        "tx-reinstall", action="reinstall", package="demo-package",
        expected="1.2.0", previous_installed=True, previous_version="1.2.0")
    check(result.rc == 0, "reinstall finalize failed: " + result.output)
    wait_for_delivery(case, fixture.server, "demo-package", count=2)
    check(case.run(["--summary"]).rc == 0, "summary after reinstall failed")
    check(fixture.server.request_count() == 2,
          "reinstall must trigger another report")
    validate_request(fixture.server.requests[1], HASH_A, "demo-package",
                     APP_UUID_DEMO)
    check(len(fixture.server.unique_keys) == 1,
          "server dedup must keep one pair for reinstall")

    case.set_dpkg({"demo-package": "1.3.0"})
    result = case.finalize(
        "tx-upgrade", action="upgrade", package="demo-package",
        expected="1.3.0", previous_installed=True, previous_version="1.2.0")
    check(result.rc == 0, "upgrade finalize failed: " + result.output)
    check("UPGRADED" in result.output, "upgrade output missing")
    wait_for_delivery(case, fixture.server, "demo-package", count=3)
    check(case.run(["--summary"]).rc == 0, "summary after upgrade failed")
    check(fixture.server.request_count() == 3,
          "upgrade with version change must trigger a report")
    validate_request(fixture.server.requests[2], HASH_A, "demo-package",
                     APP_UUID_DEMO)
    check(len(fixture.server.unique_keys) == 1,
          "upgrade must not create a new server key")

    case.set_dpkg({})
    result = case.finalize(
        "tx-uninstall", action="uninstall", package="demo-package",
        previous_installed=True, previous_version="1.3.0")
    check(result.rc == 0, "uninstall finalize failed: " + result.output)
    check("UNINSTALLED" in result.output, "uninstall output missing")
    check(case.run(["--summary"]).rc == 0, "summary after uninstall failed")
    check(fixture.server.request_count() == 3,
          "uninstall must not send a report")
    case.set_dpkg({"demo-package": "1.3.0"})
    check(case.run(["--summary"]).rc == 0, "browse summary failed")
    check(fixture.server.request_count() == 3,
          "browsing installed applications must not send a report")
    log_scenario("flow", requests=fixture.server.request_count(),
                 records=len(case.record_paths()))


def negative_case(fixture):
    case = fixture.case("negative")
    reset_server(fixture, 200)
    case.set_dpkg({"demo-package": "1.1.0"})
    result = case.finalize(
        "tx-wrong-version", action="install", package="demo-package",
        expected="1.2.0")
    check(result.rc != 0, "wrong version finalize must fail")
    check(case.run(["--summary"]).rc == 0, "summary after failed install failed")
    check(fixture.server.request_count() == 0,
          "failed version verification must not send a report")
    check(case.record_paths() == [], "failed install must not queue a record")

    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-incomplete", action="install", package="demo-package",
        expected="1.2.0", helper_completed=False)
    check(result.rc != 0, "incomplete finalize must fail")
    check(fixture.server.request_count() == 0,
          "incomplete install must not send a report")
    check(case.record_paths() == [], "incomplete install must not queue")
    case.pending_path().unlink()

    case.set_dpkg({})
    result = case.finalize(
        "tx-rollback", action="install", package="demo-package",
        expected="1.2.0",
        extra={"repair_requested": True, "repair_completed": True,
               "repair_outcome": "rolled_back"})
    check(result.rc == 0, "rollback finalize failed: " + result.output)
    check("PACKAGE_RESULT\trepair-rollback" in result.output,
          "rollback result missing: " + result.output)
    case.set_dpkg({"demo-package": "1.1.0"})
    result = case.finalize(
        "tx-restore", action="upgrade", package="demo-package",
        expected="1.2.0", previous_installed=True, previous_version="1.1.0",
        extra={"repair_requested": True, "repair_completed": True,
               "repair_outcome": "restored"})
    check(result.rc == 0, "restored finalize failed: " + result.output)
    check("PACKAGE_RESULT\trepair-restored\t{}\tdemo-package\t1.1.0".format(
              APP_UUID_DEMO) in result.output,
          "restored result missing: " + result.output)
    check(case.run(["--summary"]).rc == 0, "summary after rollback/restore failed")
    check(fixture.server.request_count() == 0,
          "rollback/restored installs must not send reports")
    check(case.record_paths() == [], "rollback/restored must not queue")
    log_scenario("negative", requests=fixture.server.request_count())


def strict_package_case(fixture):
    case = fixture.case("strict")
    reset_server(fixture, 200)
    case.set_dpkg({"demo-package": "1.2.0"})
    variants = []
    snapshot = case.app_snapshot()
    del snapshot["download"]["package"]
    variants.append(("missing-download-package", snapshot))
    variants.append(("mismatched-package",
                     case.app_snapshot(package="other-package",
                                       app_uuid=APP_UUID_DEMO)))
    variants.append(("invalid-package",
                     case.app_snapshot(package="Bad_Package",
                                       app_uuid=APP_UUID_DEMO)))
    variants.append(("empty-package",
                     case.app_snapshot(package="", app_uuid=APP_UUID_DEMO)))
    for index, (label, app_snapshot) in enumerate(variants):
        result = case.finalize(
            "tx-strict-{}".format(index), action="install", package="demo-package",
            expected="1.2.0", app_snapshot=app_snapshot)
        check(result.rc == 0,
              "install success must be unaffected for {}: {}".format(label, result.output))
        check("PACKAGE_RESULT\tinstall\t{}\tdemo-package\t1.2.0".format(
                  APP_UUID_DEMO) in result.output,
              "install result missing for " + label)
        check(case.run(["--summary"]).rc == 0, "summary failed for " + label)
        check(fixture.server.request_count() == 0,
              "strict package validation must reject " + label)
        check(case.record_paths() == [],
              "invalid package source must not be queued for " + label)
    check("report skipped" in diagnostics_text(case),
          "invalid package snapshot must leave a redacted local diagnostic")
    log_scenario("strict_package", diagnostics=len(diagnostics_text(case)))


def strict_uuid_case(fixture):
    case = fixture.case("strict-uuid")
    reset_server(fixture, 200)
    case.set_dpkg({"demo-package": "1.2.0"})
    marker = "BAD-UUID-MARKER-../../escape"

    def snapshot_without_uuid():
        snapshot = case.app_snapshot()
        snapshot.pop("uuid", None)
        return snapshot

    variants = [
        ("missing", snapshot_without_uuid()),
        ("null", dict(case.app_snapshot(), uuid=None)),
        ("number", dict(case.app_snapshot(), uuid=42)),
        ("array", dict(case.app_snapshot(), uuid=[APP_UUID_DEMO])),
        ("object", dict(case.app_snapshot(), uuid={"value": APP_UUID_DEMO})),
        ("empty", dict(case.app_snapshot(), uuid="")),
        ("pseudo-app-id", dict(case.app_snapshot(), uuid="app-id")),
        ("path-marker", dict(case.app_snapshot(), uuid=marker)),
        ("no-dashes", dict(case.app_snapshot(),
                           uuid=APP_UUID_DEMO.replace("-", ""))),
        ("short", dict(case.app_snapshot(), uuid="a0d1f132-016d-54f3-9a46-9eda6c93fb0")),
        ("nonhex", dict(case.app_snapshot(),
                        uuid="a0d1f132-016d-54f3-9a46-9eda6c93fb0g")),
        ("nil", dict(case.app_snapshot(),
                     uuid="00000000-0000-0000-0000-000000000000")),
        ("all-same", dict(case.app_snapshot(),
                          uuid="ffffffff-ffff-ffff-ffff-ffffffffffff")),
    ]
    for index, (label, snapshot) in enumerate(variants):
        result = case.finalize(
            "tx-strict-uuid-{}".format(index), action="install",
            package="demo-package", expected="1.2.0", app_snapshot=snapshot)
        check(result.rc == 0,
              "install settlement must be unaffected for invalid UUID {}: {}".format(
                  label, result.output))
        check("PACKAGE_RESULT\tinstall\t" in result.output and
              "\tdemo-package\t1.2.0" in result.output,
              "install result missing for invalid UUID " + label)
        check(not case.pending_path().exists(),
              "invalid UUID settlement must clear pending for " + label)
        check(case.run(["--summary"]).rc == 0,
              "summary failed for invalid UUID " + label)
        check(fixture.server.request_count() == 0,
              "invalid UUID must never be reported: " + label)
        check(case.record_paths() == [],
              "invalid UUID must not create a queue record: " + label)
        check(not case.queue_dir().exists(),
              "invalid UUID must not create report queue files: " + label)
        check(not case.rejected_dir().exists(),
              "invalid UUID must not create quarantine files: " + label)
    diagnostics = diagnostics_text(case)
    check("snapshot uuid missing or invalid" in diagnostics and
          "install-report" in diagnostics,
          "invalid UUID must leave a redacted local diagnostic")
    check(marker not in diagnostics,
          "malicious UUID value must not be logged in diagnostics")
    log_scenario("strict_uuid", diagnostics=len(diagnostics))


def uuid_identity_case(fixture):
    # Reinstall/upgrade of the same app while its <uuid>.json record is queued
    # during backoff is idempotent: same filename/record, original attempts and
    # deadline preserved, no random-suffix file; a 503 retry later succeeds under
    # the same filename, deletes that exact record, and the timer self-stops.
    case = fixture.case("uuid-reinstall-backoff")
    reset_server(fixture, 503)
    endpoint = fixture.server.url()
    package = "uuid-reinstall-pkg"
    app_uuid = app_uuid_for_package(package)
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    timer_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}
    case.set_dpkg({package: "1.0.0"})
    result = case.finalize(
        "tx-uuid-503", action="install", package=package, expected="1.0.0",
        app_snapshot=case.app_snapshot(package=package, version="1.0.0",
                                       app_uuid=app_uuid),
        extra_env=timer_env)
    check(result.rc == 0, "uuid install finalize failed: " + result.output)
    paths = case.record_paths()
    check(len(paths) == 1 and paths[0].name == app_uuid + ".json",
          "record must be install-reports.d/<uuid>.json: {}".format(
              [p.name for p in paths]))
    entry = read_record(paths[0])
    check(entry["id"] == app_uuid and entry["uuid"] == app_uuid and
          entry["attempts"] == 0 and entry["next_attempt_at"] == 0,
          "initial UUID record mismatch: {}".format(entry))
    result = case.run(["--install-report-tick"], extra_env=timer_env)
    check(result.rc == 0, "uuid 503 tick failed: " + result.output)
    check(fixture.server.request_count(package) == 1,
          "tick must attempt the UUID record once")
    validate_request(fixture.server.requests[-1], HASH_A, package, app_uuid)
    paths = case.record_paths()
    check(len(paths) == 1 and paths[0].name == app_uuid + ".json",
          "503 retry must retain the exact <uuid>.json file")
    failed_entry = read_record(paths[0])
    check(failed_entry["id"] == app_uuid and failed_entry["uuid"] == app_uuid and
          failed_entry["attempts"] == 1 and failed_entry["next_attempt_at"] > 0,
          "503 retry state mismatch: {}".format(failed_entry))
    deadline = failed_entry["next_attempt_at"]
    result = case.run(["--install-report-tick"], extra_env=timer_env)
    check(result.rc == 0 and fixture.server.request_count(package) == 1,
          "future backoff must not resend before deadline")

    # Reinstall/upgrade while the pending UUID record is backed off.
    for index, action in enumerate(("reinstall", "upgrade")):
        result = case.finalize(
            "tx-uuid-reinstall-{}".format(index), action=action,
            package=package, expected="1.0.0",
            previous_installed=True, previous_version="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0",
                                           app_uuid=app_uuid),
            extra_env=timer_env)
        check(result.rc == 0,
              "uuid repeat {} finalize failed: {}".format(action, result.output))
    paths = case.record_paths()
    check(len(paths) == 1 and paths[0].name == app_uuid + ".json",
          "repeat install must not create another/random-suffix file: {}".format(
              [p.name for p in paths]))
    check(read_record(paths[0]) == failed_entry,
          "repeat install must preserve original record/attempts/deadline")
    check(fixture.server.request_count(package) == 1,
          "reinstall while backoff pending must not send early")
    check(not any("stop" in line for line in read_lines(log_path)),
          "pending future backoff must keep timer active")

    make_queue_due(case, package)
    fixture.server.status = 200
    result = case.run(["--install-report-tick"], extra_env=timer_env)
    check(result.rc == 0, "uuid retry recovery tick failed: " + result.output)
    check(fixture.server.request_count(package) == 2,
          "retry after backoff must send the same UUID record once")
    validate_request(fixture.server.requests[-1], HASH_A, package, app_uuid)
    check(case.record_paths() == [],
          "same-name 2xx must delete only the delivered UUID record")
    check(read_lines(log_path)[-1] ==
          "--user --no-block stop appstore.timer",
          "tick must self-stop after the UUID queue drains: {}".format(
              read_lines(log_path)))

    # Same package name with a different application UUID must not be merged:
    # both records coexist and are delivered with their own UUID.
    same_pkg_case = fixture.case("uuid-same-package")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    shared_pkg = "shared-uuid-package"
    uuid_a = app_uuid_for("same-package-app-a")
    uuid_b = app_uuid_for("same-package-app-b")
    check(uuid_a != uuid_b, "same-package fixtures need distinct UUIDs")
    log_path = same_pkg_case.directory / "systemctl.log"
    fake = write_fake_systemctl(same_pkg_case.directory / "fake-systemctl", log_path)
    timer_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}
    same_pkg_case.set_dpkg({shared_pkg: "1.0.0"})
    for index, app_uuid_value in enumerate((uuid_a, uuid_b)):
        result = same_pkg_case.finalize(
            "tx-same-pkg-{}".format(index), action="install",
            app_id=app_uuid_value, package=shared_pkg, expected="1.0.0",
            app_snapshot=same_pkg_case.app_snapshot(
                package=shared_pkg, version="1.0.0", app_uuid=app_uuid_value),
            extra_env=timer_env)
        check(result.rc == 0,
              "same-package UUID install failed: " + result.output)
    paths = same_pkg_case.record_paths()
    check([p.name for p in paths] == sorted([uuid_a + ".json", uuid_b + ".json"]),
          "distinct UUIDs for the same package must coexist: {}".format(
              [p.name for p in paths]))
    check({read_record(p)["uuid"] for p in paths} == {uuid_a, uuid_b},
          "same-package record UUID fields must stay distinct")
    result = same_pkg_case.run(["--install-report-tick"], extra_env=timer_env)
    check(result.rc == 0, "same-package tick failed: " + result.output)
    check(fixture.server.request_count(shared_pkg) == 2,
          "same package with two UUIDs must deliver two reports")
    delivered = {}
    for record in fixture.server.snapshot_requests():
        parsed = json.loads(record["body"].decode("utf-8"))
        if parsed.get("package") == shared_pkg:
            delivered[parsed["uuid"]] = record
    check(set(delivered.keys()) == {uuid_a, uuid_b},
          "same-package deliveries must carry both distinct UUIDs: {}".format(
              delivered.keys()))
    for uuid_value, record in delivered.items():
        validate_request(record, HASH_A, shared_pkg, uuid_value)
    check(same_pkg_case.record_paths() == [],
          "same-package tick must delete both delivered files")

    # Lock-busy concurrent reinstall/upgrade is idempotent for an existing
    # backed-off UUID record and publishes another app's record under its exact
    # UUID filename without random suffixes.
    lock_case = fixture.case("uuid-lock-busy")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    lock_pkg = "uuid-lock-busy-pkg"
    lock_uuid = app_uuid_for_package(lock_pkg)
    other_pkg = "uuid-lock-other-pkg"
    other_uuid = app_uuid_for_package(other_pkg)
    locked_entry = queue_entry(lock_uuid, lock_pkg, endpoint, attempts=2,
                               next_attempt_at=4102444800, app_uuid=lock_uuid)
    lock_case.seed_records([locked_entry])
    lock_path = lock_case.queue_dir() / (lock_uuid + ".json")
    lock_before = lock_path.read_text(encoding="utf-8")
    lock_log = lock_case.directory / "systemctl.log"
    lock_fake = write_fake_systemctl(lock_case.directory / "fake-systemctl", lock_log)
    lock_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(lock_fake)}
    lock_case.set_dpkg({lock_pkg: "1.0.0", other_pkg: "1.0.0"})
    lock_fd = os.open(str(lock_case.state / "install-reports.lock"),
                      os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        result = lock_case.finalize(
            "tx-lock-busy-reinstall", action="upgrade", package=lock_pkg,
            expected="1.0.0", previous_installed=True, previous_version="1.0.0",
            app_snapshot=lock_case.app_snapshot(
                package=lock_pkg, version="1.0.0", app_uuid=lock_uuid),
            extra_env=lock_env)
        check(result.rc == 0,
              "lock-busy reinstall finalize failed: " + result.output)
        check(len(lock_case.record_paths()) == 1 and
              lock_path.read_text(encoding="utf-8") == lock_before,
              "lock-busy duplicate must preserve the original UUID record")
        result = lock_case.finalize(
            "tx-lock-busy-other", action="install", package=other_pkg,
            expected="1.0.0",
            app_snapshot=lock_case.app_snapshot(
                package=other_pkg, version="1.0.0", app_uuid=other_uuid),
            extra_env=lock_env)
        check(result.rc == 0,
              "lock-busy other finalize failed: " + result.output)
        paths = lock_case.record_paths()
        check([p.name for p in paths] == sorted(
                  [lock_uuid + ".json", other_uuid + ".json"]),
              "lock-busy enqueue must use exact UUID filenames: {}".format(
                  [p.name for p in paths]))
        check(read_record(lock_case.queue_dir() / (lock_uuid + ".json")) ==
              locked_entry,
              "lock-busy duplicate must preserve attempts/deadline")
        other_entry = read_record(lock_case.queue_dir() /
                                  (other_uuid + ".json"))
        check(other_entry["id"] == other_uuid and
              other_entry["uuid"] == other_uuid and
              other_entry["attempts"] == 0,
              "lock-busy new record mismatch: {}".format(other_entry))
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)

    # Legacy no-UUID record compatibility: old record still delivers its exact
    # three-field body, while a new UUID install of the same package is not
    # suppressed by it and delivers the exact four-field body.
    legacy = fixture.case("uuid-legacy-compat")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    legacy_pkg = "legacy-uuid-compat-pkg"
    new_uuid = app_uuid_for("legacy-uuid-compat-new")
    legacy_log = legacy.directory / "systemctl.log"
    legacy_fake = write_fake_systemctl(legacy.directory / "fake-systemctl",
                                       legacy_log)
    legacy_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(legacy_fake)}
    legacy.seed_records([
        queue_entry("legacy-random-compat-entry", legacy_pkg, endpoint)
    ])
    legacy.set_dpkg({legacy_pkg: "1.0.0"})
    result = legacy.finalize(
        "tx-legacy-and-new", action="install", app_id=new_uuid,
        package=legacy_pkg, expected="1.0.0",
        app_snapshot=legacy.app_snapshot(
            package=legacy_pkg, version="1.0.0", app_uuid=new_uuid),
        extra_env=legacy_env)
    check(result.rc == 0, "legacy+new finalize failed: " + result.output)
    paths = legacy.record_paths()
    check([p.name for p in paths] == sorted(
              ["legacy-random-compat-entry.json", new_uuid + ".json"]),
          "new UUID install must not be suppressed by legacy same-package record: {}".format(
              [p.name for p in paths]))
    legacy_entry = read_record(
        legacy.queue_dir() / "legacy-random-compat-entry.json")
    check("uuid" not in legacy_entry and
          legacy_entry["id"] == "legacy-random-compat-entry",
          "legacy record must remain three-field/without uuid")
    new_entry = read_record(legacy.queue_dir() / (new_uuid + ".json"))
    check(new_entry["id"] == new_uuid and new_entry["uuid"] == new_uuid,
          "new record must carry the real application UUID")
    result = legacy.run(["--install-report-tick"], extra_env=legacy_env)
    check(result.rc == 0, "legacy+new tick failed: " + result.output)
    records = fixture.server.snapshot_requests()
    legacy_body_record = None
    new_body_record = None
    for record in records:
        parsed = json.loads(record["body"].decode("utf-8"))
        if parsed.get("package") != legacy_pkg:
            continue
        if "uuid" in parsed:
            new_body_record = record
        else:
            legacy_body_record = record
    check(legacy_body_record is not None and new_body_record is not None,
          "legacy and new reports must both be delivered")
    validate_request(legacy_body_record, HASH_A, legacy_pkg)
    validate_request(new_body_record, HASH_A, legacy_pkg, new_uuid)
    check(legacy.record_paths() == [],
          "legacy+new tick must delete both delivered records")

    # Reconcile a completed helper transaction on startup/summary with UUID.
    reconcile = fixture.case("uuid-reconcile")
    reset_server(fixture, 200)
    reconcile_pkg = "uuid-reconcile-pkg"
    reconcile_uuid = app_uuid_for_package(reconcile_pkg)
    reconcile.set_dpkg({reconcile_pkg: "1.0.0"})
    reconcile.write_pending(
        "tx-uuid-reconcile", action="install", package=reconcile_pkg,
        expected="1.0.0", helper_completed=False,
        app_snapshot=reconcile.app_snapshot(
            package=reconcile_pkg, version="1.0.0", app_uuid=reconcile_uuid))
    result = reconcile.run(["--summary"], timeout=15)
    check(result.rc == 0, "uuid reconcile summary failed: " + result.output)
    check(not reconcile.pending_path().exists(),
          "reconcile must settle completed pending install")
    check(reconcile_pkg == "uuid-reconcile-pkg" and
          reconcile_uuid in reconcile.installed(),
          "reconcile must persist the installed record")
    wait_for_request(fixture.server, package=reconcile_pkg)
    validate_request(fixture.server.requests[-1], HASH_A, reconcile_pkg,
                     reconcile_uuid)
    check(reconcile.record_paths() == [],
          "reconcile report must clear after delivery")

    # UUID path occupied by other valid record or symlink: never overwrite or
    # delete the occupant; install settles, report is skipped with diagnostic.
    for kind in ("valid", "symlink", "corrupt"):
        occupied = fixture.case("uuid-occupied-" + kind)
        reset_server(fixture, 200)
        endpoint = fixture.server.url()
        occupied_pkg = "occupied-{}-pkg".format(kind)
        occupied_uuid = app_uuid_for("occupied-" + kind)
        occupied.set_dpkg({occupied_pkg: "1.0.0"})
        occupied_log = occupied.directory / "systemctl.log"
        occupied_fake = write_fake_systemctl(
            occupied.directory / "fake-systemctl", occupied_log)
        occupied_env = {
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(occupied_fake)}
        occupied_path = occupied.queue_dir() / (occupied_uuid + ".json")
        occupant_bytes = None
        if kind == "valid":
            write_record_atomic(
                occupied_path,
                queue_entry(occupied_uuid, "occupied-other-package", endpoint,
                            attempts=3, next_attempt_at=4102444800,
                            app_uuid=occupied_uuid))
            occupant_bytes = occupied_path.read_bytes()
        elif kind == "symlink":
            outside = occupied.directory / "outside-uuid-occupant.json"
            outside.write_text("keep-outside", encoding="utf-8")
            occupied.queue_dir().mkdir(parents=True, exist_ok=True)
            os.symlink(outside, occupied_path)
            occupant_bytes = outside.read_bytes()
        else:
            occupied.queue_dir().mkdir(parents=True, exist_ok=True)
            occupant_bytes = b'{"schema_version":1,"entries":['
            occupied_path.write_bytes(occupant_bytes)
            os.chmod(occupied_path, 0o600)
        result = occupied.finalize(
            "tx-occupied-" + kind, action="install", package=occupied_pkg,
            expected="1.0.0",
            app_snapshot=occupied.app_snapshot(
                package=occupied_pkg, version="1.0.0",
                app_uuid=occupied_uuid),
            extra_env=occupied_env)
        check(result.rc == 0,
              "occupied UUID path install must settle ({}) : {}".format(
                  kind, result.output))
        check(fixture.server.request_count() == 0,
              "occupied UUID path must skip reporting for " + kind)
        if kind == "corrupt":
            check("quarantine" in diagnostics_text(occupied),
                  "corrupt UUID occupant must leave quarantine diagnostic")
        else:
            check("occupied" in diagnostics_text(occupied),
                  "occupied UUID path must leave diagnostic for " + kind)
        if kind == "valid":
            check(occupied_path.read_bytes() == occupant_bytes,
                  "existing valid occupant must never be overwritten/deleted")
            check(len(occupied.record_paths()) == 1,
                  "valid occupant must remain the only record")
        elif kind == "symlink":
            check(occupied_path.is_symlink() and
                  (occupied.directory / "outside-uuid-occupant.json").read_text(
                      encoding="utf-8") == "keep-outside",
                  "symlink occupant must stay untouched")
        else:
            rejected = occupied.rejected_paths()
            check(len(rejected) == 1 and
                  rejected[0].read_bytes() == occupant_bytes,
                  "corrupt occupant bytes must be preserved in quarantine")
            check(len(occupied.record_paths()) == 1 and
                  read_record(occupied.record_paths()[0])["uuid"] == occupied_uuid,
                  "new record may publish only after corrupt occupant quarantined")

    # UUID filename/content mismatch and invalid UUID value are quarantined.
    mismatch = fixture.case("uuid-quarantine-mismatch")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    mismatch_uuid = app_uuid_for("mismatch-file")
    wrong_uuid = app_uuid_for("mismatch-other")
    mismatch_entry = queue_entry(mismatch_uuid, "mismatch-pkg", endpoint,
                                 app_uuid=mismatch_uuid)
    mismatch_entry["uuid"] = wrong_uuid
    mismatch_path = mismatch.queue_dir() / (mismatch_uuid + ".json")
    write_record_atomic(mismatch_path, mismatch_entry)
    mismatch_bytes = mismatch_path.read_bytes()
    invalid_id = app_uuid_for("invalid-value")
    invalid_entry = queue_entry(invalid_id, "invalid-uuid-pkg", endpoint,
                                app_uuid=invalid_id)
    invalid_entry["uuid"] = "../escape"
    invalid_path = mismatch.queue_dir() / (invalid_id + ".json")
    write_record_atomic(invalid_path, invalid_entry)
    invalid_bytes = invalid_path.read_bytes()
    log_path = mismatch.directory / "systemctl.log"
    fake = write_fake_systemctl(mismatch.directory / "fake-systemctl", log_path)
    result = mismatch.run(
        ["--install-report-tick"],
        extra_env={"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)})
    check(result.rc == 0, "uuid mismatch tick failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "mismatched/invalid UUID records must not be sent")
    check(mismatch.record_paths() == [],
          "mismatched/invalid UUID records must leave main queue")
    rejected = {path.name: path.read_bytes() for path in mismatch.rejected_paths()}
    check(rejected.get(mismatch_uuid + ".json") == mismatch_bytes and
          rejected.get(invalid_id + ".json") == invalid_bytes,
          "quarantined UUID mismatch records must preserve original bytes")
    check(read_lines(log_path) == ["--user --no-block stop appstore.timer"],
          "quarantine-only tick must stop timer once")
    log_scenario("uuid_identity", requests=fixture.server.request_count())


def cross_device_case(fixture):
    case = fixture.case("cross")
    reset_server(fixture, 200)
    case.set_serial(SERIAL_A_RAW)
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize("tx-a-demo", action="install", package="demo-package",
                           expected="1.2.0")
    check(result.rc == 0, "device A install failed: " + result.output)
    wait_for_delivery(case, fixture.server, "demo-package")
    check(case.run(["--summary"]).rc == 0, "device A summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "demo-package",
                     APP_UUID_DEMO)
    case.set_serial(SERIAL_B_RAW)
    result = case.finalize("tx-b-demo", action="install", package="demo-package",
                           expected="1.2.0")
    check(result.rc == 0, "device B install failed: " + result.output)
    wait_for_delivery(case, fixture.server, "demo-package", count=2)
    check(case.run(["--summary"]).rc == 0, "device B summary failed")
    validate_request(fixture.server.requests[-1], HASH_B, "demo-package",
                     APP_UUID_DEMO)
    case.set_serial(SERIAL_A_RAW)
    case.set_dpkg({"demo-package": "1.2.0", "other-package": "0.5.0"})
    other_uuid = app_uuid_for_package("other-package")
    result = case.finalize("tx-a-other", app_id=other_uuid, action="install",
                           package="other-package", expected="0.5.0",
                           app_snapshot=case.app_snapshot(
                               package="other-package", version="0.5.0"))
    check(result.rc == 0, "other-package install failed: " + result.output)
    wait_for_delivery(case, fixture.server, "other-package")
    check(case.run(["--summary"]).rc == 0, "other-package summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "other-package",
                     other_uuid)
    check(fixture.server.unique_keys == {
        (HASH_A, "demo-package"),
        (HASH_B, "demo-package"),
        (HASH_A, "other-package"),
    }, "unexpected server de-duplication keys: {}".format(fixture.server.unique_keys))
    check(fixture.server.request_count() == 3,
          "expected three reports across devices/packages")
    log_scenario("cross_device", requests=fixture.server.request_count())


def retry_case(fixture):
    case = fixture.case("retry")
    reset_server(fixture, 200)
    for status in (500, 408, 429):
        package = "retry-{}".format(status)
        fixture.server.status = status
        fixture.server.reset_requests()
        case.set_dpkg({package: "1.0.0"})
        result = case.finalize(
            "tx-{}".format(status), action="install", package=package,
            expected="1.0.0",
            app_snapshot=case.app_snapshot(package=package, version="1.0.0"))
        check(result.rc == 0, "install finalize failed for {}: {}".format(
              status, result.output))
        wait_for_detached_attempt(case, fixture.server, package, attempts=1, count=1)
        check(fixture.server.request_count(package) == 1,
              "successful install should attempt a report immediately")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["package"] == package,
              "retryable status {} must retain queue record".format(status))
        check(entries[0]["attempts"] == 1,
              "finalize attempt should persist attempts=1")
        scheduled = entries[0]["next_attempt_at"]
        first_record = fixture.server.snapshot_requests()[-1]
        check_production_backoff_deadline(
            scheduled, first_record["received_wall"], time.time(), 1,
            "status {} first failure".format(status))
        result = case.run(["--summary"])
        check(result.rc == 0, "summary must succeed even when report fails")
        check(fixture.server.request_count(package) == 1,
              "immediate summary must not bypass production backoff")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["attempts"] == 1 and
              entries[0]["next_attempt_at"] == scheduled,
              "immediate summary must not alter the persisted schedule")
        make_queue_due(case, package)
        result = case.run(["--summary"])
        check(result.rc == 0, "summary after backoff failed: " + result.output)
        check(fixture.server.request_count(package) == 2,
              "summary should retry the due record once")
        entries = case.queue_entries()
        check(len(entries) == 1 and entries[0]["attempts"] == 2,
              "attempts must accumulate across failures")
        scheduled = entries[0]["next_attempt_at"]
        second_record = fixture.server.snapshot_requests()[-1]
        check_production_backoff_deadline(
            scheduled, second_record["received_wall"], time.time(), 2,
            "status {} second failure".format(status))
        result = case.run(["--summary"])
        check(result.rc == 0, "early summary after second failure failed")
        check(fixture.server.request_count(package) == 2,
              "early refresh must not bypass the second backoff deadline")
        make_queue_due(case, package)
        fixture.server.status = 200
        result = case.run(["--summary"])
        check(result.rc == 0, "retry summary failed: " + result.output)
        check(fixture.server.request_count(package) == 3,
              "status {} should be delivered after backoff".format(status))
        validate_request(fixture.server.requests[-1], HASH_A, package,
                         app_uuid_for_package(package))
        check(case.record_paths() == [],
              "record must be deleted after status {} succeeds".format(status))
        check((HASH_A, package) in fixture.server.unique_keys,
              "server must record delivered pair for status {}".format(status))
        check(case.run(["--summary"]).rc == 0, "final summary failed")
        check(fixture.server.request_count(package) == 3,
              "delivered report must not be sent again")

    # Offline connection failure and later recovery.
    reset_server(fixture, 200)
    offline_endpoint = fixture.server.url()
    offline_port = fixture.server.port
    fixture.server.close()
    case.set_dpkg({"offline-pkg": "1.0.0"})
    result = case.finalize(
        "tx-offline", action="install", package="offline-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="offline-pkg", version="1.0.0"),
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": offline_endpoint})
    check(result.rc == 0, "offline install failed: " + result.output)
    check(result.elapsed < 2.0,
          "offline install must not wait for the detached report helper")
    wait_for_queue_attempts(case, "offline-pkg", 1)
    wait_for_flush_idle(case)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "offline-pkg" and
          entries[0]["attempts"] == 1,
          "offline failure at finalize must retain queue record")
    offline_schedule = entries[0]["next_attempt_at"]
    result = case.run(["--summary"])
    check(result.rc == 0, "summary must survive connection failure")
    check(result.elapsed < 4.0, "offline summary must be bounded")
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "offline-pkg" and
          entries[0]["attempts"] == 1 and
          entries[0]["next_attempt_at"] == offline_schedule,
          "offline failure must retain queue record and backoff schedule")
    fixture.server = MockServer(
        fixture.server_cert, fixture.server_key, port=offline_port)
    fixture.server.status = 200
    fixture.server.delay = 0.0
    fixture.server.reset_requests()
    make_queue_due(case, "offline-pkg")
    result = case.run(["--summary"])
    check(result.rc == 0, "online summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "offline-pkg",
                     app_uuid_for_package("offline-pkg"))
    check(case.record_paths() == [], "offline record must clear after delivery")

    # Timeout bounded and retained then delivered later.
    fixture.server.reset_requests()
    case.set_dpkg({"timeout-pkg": "1.0.0"})
    fixture.server.delay = 2.0
    result = case.finalize(
        "tx-timeout", action="install", package="timeout-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="timeout-pkg", version="1.0.0"))
    check(result.rc == 0, "timeout install failed: " + result.output)
    check(result.elapsed < 1.5,
          "finalize must return before the slow report request completes, took {:.2f}s".format(
              result.elapsed))
    wait_for_queue_attempts(case, "timeout-pkg", 1)
    wait_for_flush_idle(case)
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "timeout-pkg" and
          entries[0]["attempts"] == 1,
          "timeout at finalize must retain queue record")
    make_queue_due(case, "timeout-pkg")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary must survive report timeout")
    check(result.elapsed < 4.0,
          "report timeout must be bounded, took {:.2f}s".format(result.elapsed))
    entries = case.queue_entries()
    check(len(entries) == 1 and entries[0]["package"] == "timeout-pkg" and
          entries[0]["attempts"] == 2,
          "timeout must retain queue record and count the retry")
    fixture.server.delay = 0.0
    make_queue_due(case, "timeout-pkg")
    result = case.run(["--summary"])
    check(result.rc == 0, "summary after timeout recovery failed")
    validate_request(fixture.server.requests[-1], HASH_A, "timeout-pkg",
                     app_uuid_for_package("timeout-pkg"))
    check(case.record_paths() == [], "timeout record must clear after delivery")
    log_scenario("retry", requests=fixture.server.request_count())


def production_backoff_case(fixture):
    # Exercise the real client with production defaults (no backoff override
    # env): attempts 1/2/3/10 persist the 30/120/600/43200s tiers with jitter
    # bounds and absolute deadlines, and early refreshes never bypass them.
    for attempts_before, label in [
        (0, "prod-tier1"),
        (1, "prod-tier2"),
        (2, "prod-tier3"),
        (9, "prod-tier10"),
    ]:
        case = fixture.case("backoff-" + label)
        reset_server(fixture, 500)
        endpoint = fixture.server.url()
        package = label + "-pkg"
        case.seed_records([
            queue_entry(label + "-id", package, endpoint,
                        attempts=attempts_before, next_attempt_at=0)
        ])
        result = case.run(["--summary"], timeout=10)
        check(result.rc == 0, label + " summary failed: " + result.output)
        check(fixture.server.request_count(package) == 1,
              "{} must attempt once, got {}".format(
                  label, fixture.server.request_count(package)))
        entry = case.record_for_package(package)
        check(entry is not None and entry["attempts"] == attempts_before + 1,
              "{} must persist attempts={}: {}".format(
                  label, attempts_before + 1, entry))
        record = fixture.server.snapshot_requests()[-1]
        observed = time.time()
        check_production_backoff_deadline(
            entry["next_attempt_at"], record["received_wall"], observed,
            attempts_before + 1, label)
        deadline = entry["next_attempt_at"]
        early = case.run(["--summary"], timeout=10)
        check(early.rc == 0, label + " early summary failed: " + early.output)
        check(fixture.server.request_count(package) == 1,
              "{} early refresh bypassed production backoff".format(label))
        entry_after = case.record_for_package(package)
        check(entry_after is not None and
              entry_after["attempts"] == attempts_before + 1 and
              entry_after["next_attempt_at"] == deadline,
              "{} early refresh changed persisted schedule: {}".format(
                  label, entry_after))
        log_scenario(
            "production_backoff_tier",
            package=package,
            attempts_before=attempts_before,
            attempts_after=entry["attempts"],
            deadline=deadline,
            deadline_delta=round(deadline - record["received_wall"], 3),
            early_requests=fixture.server.request_count(package),
        )
    log_scenario("production_backoff", requests=fixture.server.request_count())


def permanent_case(fixture):
    case = fixture.case("permanent")
    reset_server(fixture, 422)
    case.set_dpkg({"bad-422-pkg": "1.0.0"})
    result = case.finalize(
        "tx-422", action="install", package="bad-422-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="bad-422-pkg", version="1.0.0"))
    check(result.rc == 0, "422 install failed: " + result.output)
    wait_for_delivery(case, fixture.server, "bad-422-pkg")
    check(fixture.server.request_count("bad-422-pkg") == 1,
          "422 must be attempted once")
    check(case.record_paths() == [], "422 must be removed from main queue")
    rejected = case.rejected_paths()
    check(len(rejected) == 1, "422 must move the record to rejected quarantine")
    rejected_entry = read_record(rejected[0])
    check(rejected_entry["package"] == "bad-422-pkg",
          "rejected quarantine must preserve the original event")
    check(case.run(["--summary"]).rc == 0, "summary after 422 failed")
    check(fixture.server.request_count("bad-422-pkg") == 1,
          "422 must not loop on later startup")
    check("permanent HTTP status 422" in diagnostics_text(case),
          "permanent failure must leave a redacted local diagnostic")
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
        app_snapshot=case.app_snapshot(package="bad-one", version="1.0.0"))
    check(result.rc == 0, "bad-one install failed: " + result.output)
    wait_for_detached_attempt(case, fixture.server, "bad-one", attempts=1, count=1)
    result = case.finalize(
        "tx-good-two", action="install", package="good-two", expected="2.0.0",
        app_snapshot=case.app_snapshot(package="good-two", version="2.0.0"))
    check(result.rc == 0, "good-two install failed: " + result.output)
    wait_for_detached_attempt(case, fixture.server, "good-two", attempts=1, count=1)
    check(len(case.record_paths()) == 2, "two records should be queued")
    fixture.server.reset_requests()
    fixture.server.status = status_for
    early_mixed = case.run(["--summary"])
    check(early_mixed.rc == 0, "summary with mixed queue failed")
    check(fixture.server.request_count() == 0,
          "mixed queue records must stay backed off until deadline")
    make_queue_due(case)
    check(case.run(["--summary"]).rc == 0, "summary with mixed queue after deadline failed")
    check(fixture.server.request_count("bad-one") == 1,
          "bad package should be attempted once")
    check(fixture.server.request_count("good-two") == 1,
          "single bad package must not block the next package")
    check(case.record_paths() == [], "mixed queue must be fully settled")
    check(len(case.rejected_paths()) == 2,
          "rejected records must stay in quarantine")
    check((HASH_A, "good-two") in fixture.server.unique_keys,
          "good package must be accepted")
    check((HASH_A, "bad-one") not in fixture.server.unique_keys,
          "rejected package must not enter server unique set")

    # Redirects must not be followed and land in rejected quarantine.
    fixture.server.reset_requests()
    fixture.server.status = 302
    fixture.server.extra_headers = {"Location": fixture.server.url() + "/redirected"}
    case.set_dpkg({"redirect-pkg": "1.0.0"})
    result = case.finalize(
        "tx-redirect", action="install", package="redirect-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="redirect-pkg", version="1.0.0"))
    check(result.rc == 0, "redirect install failed: " + result.output)
    wait_for_delivery(case, fixture.server, "redirect-pkg")
    check(len(fixture.server.requests) == 1,
          "redirect must not be followed, got {}".format(
              [item["path"] for item in fixture.server.requests]))
    check(fixture.server.requests[0]["path"] == "/v1/installations",
          "only the configured endpoint path may be requested")
    check(case.record_paths() == [], "redirect record must leave main queue")
    check(len(case.rejected_paths()) == 3, "redirect record must be quarantined")
    fixture.server.extra_headers = {}
    fixture.server.status = 200

    # Temporary TLS/trust failures retain records; later trusted delivery works.
    case.set_dpkg({"tls-pkg": "1.0.0"})
    fixture.server.reset_requests()
    result = case.finalize(
        "tx-tls", action="install", package="tls-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="tls-pkg", version="1.0.0"),
        extra_env={"M5APPSTORE_INSTALL_REPORT_CA_BUNDLE": ""})
    check(result.rc == 0, "TLS install failed: " + result.output)
    wait_for_queue_attempts(case, "tls-pkg", 1)
    wait_for_flush_idle(case)
    check(fixture.server.request_count() == 0,
          "untrusted certificate at finalize must fail before sending an HTTP request")
    check(case.record_for_package("tls-pkg") is not None,
          "TLS failure must retain queue record")
    make_queue_due(case, "tls-pkg")
    result = case.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_CA_BUNDLE": ""})
    check(result.rc == 0, "summary must survive untrusted CA failure")
    check(fixture.server.request_count() == 0,
          "untrusted certificate must fail before sending an HTTP request")
    entry = case.record_for_package("tls-pkg")
    check(entry is not None and entry["attempts"] == 2,
          "untrusted CA must retain queue record and count retry")
    make_queue_due(case, "tls-pkg")
    result = case.run(["--summary"])
    check(result.rc == 0, "TLS recovery summary failed")
    validate_request(fixture.server.requests[-1], HASH_A, "tls-pkg",
                     app_uuid_for_package("tls-pkg"))
    check(case.record_paths() == [], "TLS record must clear after trusted retry")

    fixture.server.reset_requests()
    case.set_dpkg({"tls-host-pkg": "1.0.0"})
    wrong_host = {"M5APPSTORE_INSTALL_REPORT_URL": fixture.server.url(host="127.0.0.1")}
    result = case.finalize(
        "tx-tls-host", action="install", package="tls-host-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="tls-host-pkg", version="1.0.0"),
        extra_env=wrong_host)
    check(result.rc == 0, "hostname mismatch install failed: " + result.output)
    wait_for_queue_attempts(case, "tls-host-pkg", 1)
    wait_for_flush_idle(case)
    check(fixture.server.request_count() == 0,
          "hostname mismatch must fail before sending an HTTP request")
    entry = case.record_for_package("tls-host-pkg")
    check(entry is not None and entry["endpoint"] == wrong_host["M5APPSTORE_INSTALL_REPORT_URL"],
          "wrong-host record must stay bound to its configured endpoint")
    make_queue_due(case, "tls-host-pkg")
    result = case.run(["--summary"], extra_env=wrong_host)
    check(result.rc == 0, "summary must survive hostname verification failure")
    check(fixture.server.request_count() == 0,
          "hostname mismatch must not send even on retry")
    entry = case.record_for_package("tls-host-pkg")
    check(entry is not None and entry["attempts"] == 2,
          "hostname mismatch must retain queue record and count retry")
    log_scenario("permanent", rejected=len(case.rejected_paths()))


def no_config_and_bad_serial_case(fixture):
    case = fixture.case("disabled")
    reset_server(fixture, 200)
    case.set_dpkg({"demo-package": "1.2.0"})
    result = case.finalize(
        "tx-disabled", action="install", package="demo-package", expected="1.2.0",
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": ""})
    check(result.rc == 0, "no-config install failed: " + result.output)
    result = case.run(["--summary"], extra_env={"M5APPSTORE_INSTALL_REPORT_URL": ""})
    check(result.rc == 0, "no-config summary failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "unconfigured endpoint must not send requests")
    check(case.record_paths() == [] and
          not (case.state / "install-reports.json").exists(),
          "unconfigured endpoint must not create a queue")

    case2 = fixture.case("http-endpoint")
    case2.set_dpkg({"demo-package": "1.2.0"})
    result = case2.finalize(
        "tx-http", action="install", package="demo-package", expected="1.2.0",
        extra_env={"M5APPSTORE_INSTALL_REPORT_URL": "http://localhost/v1/installations"})
    check(result.rc == 0, "invalid endpoint install failed: " + result.output)
    check("install-report" in result.output and "URL" in result.output,
          "invalid endpoint override must emit a redacted local diagnostic: " +
          result.output)
    check(case2.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_URL": "http://localhost/v1/installations"}).rc == 0,
        "invalid endpoint summary failed")
    check(fixture.server.request_count() == 0,
          "plain HTTP endpoint must not send reports")
    check(case2.record_paths() == [], "plain HTTP endpoint must not create queue")

    case3 = fixture.case("bad-serial")
    fixture.server.reset_requests()
    case3.set_dpkg({"serial-pkg": "1.0.0"})
    invalid_serials = [
        None, b"", b"0000000000000000", b"00001234abcdef0",
        b"00001234abcdef012", b"zzzzzzzzzzzzzzzz", b"00001234ABCDEF0G",
        b"  \r\n\x00", b"00001234\x00abcdef0",
    ]
    for index, raw in enumerate(invalid_serials):
        case3.set_serial(raw)
        result = case3.finalize(
            "tx-serial-{}".format(index), action="install", package="serial-pkg",
            expected="1.0.0",
            app_snapshot=case3.app_snapshot(package="serial-pkg", version="1.0.0"))
        check(result.rc == 0,
              "install must succeed without a valid serial: " + result.output)
        check("PACKAGE_RESULT\tinstall\t{}\tserial-pkg\t1.0.0".format(
                  app_uuid_for_package("serial-pkg")) in result.output,
              "install result missing for invalid serial")
        check(case3.run(["--summary"]).rc == 0,
              "summary with invalid serial failed")
        check(fixture.server.request_count() == 0,
              "invalid serial must not fabricate an identifier or send")
        check(case3.record_paths() == [],
              "invalid serial must not queue a report")
        check("install-report" in result.output and "serial" in result.output,
              "invalid serial must emit a visible redacted local diagnostic: " +
              result.output)
        for raw_text in (result.output, diagnostics_text(case3)):
            for leak in SERIAL_LEAKS:
                check(leak not in raw_text, "raw serial leaked into diagnostics")
    check(diagnostics_text(case3) != "",
          "invalid serial diagnostics must be persisted locally")
    log_scenario("no_config_bad_serial", requests=fixture.server.request_count())


def retry_after_and_403_case(fixture):
    # 403 retries with backoff and diagnostic, then succeeds.
    case = fixture.case("cloudflare-403")
    package = "cloudflare-403-pkg"
    endpoint = fixture.server.url()
    reset_server(fixture, 200)
    case.seed_records([queue_entry("cloudflare-entry", package, endpoint)])
    guard = threading.Lock()
    attempts = {"count": 0}

    def status_403(method, path, body):
        with guard:
            attempts["count"] += 1
            return 403 if attempts["count"] == 1 else 200

    fixture.server.status = status_403
    fixture.server.response_body = b"error code: 1010 marker"
    result = case.run(["--summary"], timeout=10)
    check(result.rc == 0, "summary with 403 failed: " + result.output)
    entry = case.record_for_package(package)
    check(entry is not None and entry["attempts"] == 1,
          "403 must retain record with attempts=1")
    scheduled = entry["next_attempt_at"]
    check_production_backoff_deadline(
        scheduled, fixture.server.snapshot_requests()[-1]["received_wall"],
        time.time(), 1, "HTTP 403 first failure")
    check("HTTP 403" in diagnostics_text(case),
          "403 must leave a redacted local diagnostic")
    check("1010 marker" not in diagnostics_text(case) and
          "1010 marker" not in result.output,
          "403 response body must not be logged")
    fixture.server.response_body = b""
    early = case.run(["--summary"], timeout=10)
    check(early.rc == 0, "early summary after 403 failed")
    check(fixture.server.request_count(package) == 1,
          "early refresh resent a 403 record before backoff")
    make_queue_due(case, package)
    late = case.run(["--summary"], timeout=10)
    check(late.rc == 0, "recovery summary after 403 failed: " + late.output)
    check(fixture.server.request_count(package) == 2,
          "403 record must retry after backoff and succeed")
    check(case.record_paths() == [], "403 queue must clear after success")
    records = fixture.server.snapshot_requests()
    check([record["response_status"] for record in records] == [403, 200],
          "unexpected 403 retry status sequence")
    for record in records:
        validate_request(record, HASH_A, package)

    # Retry-After subcases.
    def retry_after_subcase(name, status, header_items=(), headers=None,
                            min_wait=2.0, max_deadline_wait=6.0,
                            server_deadline=None, local_backoff=False):
        subcase = fixture.case(name)
        sub_package = name.replace("_", "-") + "-pkg"
        reset_server(fixture, status)
        subcase.seed_records([queue_entry(name + "-entry", sub_package,
                                          fixture.server.url())])
        fixture.server.extra_headers = dict(headers or {})
        fixture.server.extra_header_items = list(header_items)
        started_wall = time.time()
        result = subcase.run(["--summary"], timeout=10)
        check(result.rc == 0, "{} summary failed: {}".format(name, result.output))
        entry = subcase.record_for_package(sub_package)
        check(entry is not None and entry["attempts"] == 1,
              "{} must persist attempts=1".format(name))
        scheduled = entry["next_attempt_at"]
        first_record = fixture.server.snapshot_requests()[-1]
        observed_wall = time.time()
        if local_backoff:
            check_production_backoff_deadline(
                scheduled, first_record["received_wall"], observed_wall, 1, name)
        else:
            check(scheduled >= int(started_wall) + int(min_wait),
                  "{} deadline {} too early".format(name, scheduled))
            check(scheduled <= int(time.time()) + int(max_deadline_wait),
                  "{} deadline {} not sane".format(name, scheduled))
        if server_deadline is not None:
            check(abs(scheduled - server_deadline) <= 1,
                  "{} server deadline not preserved: {} vs {}".format(
                      name, scheduled, server_deadline))
        early = subcase.run(["--summary"], timeout=10)
        check(early.rc == 0, "{} early summary failed".format(name))
        check(fixture.server.request_count(sub_package) == 1,
              "{} early refresh sent before deadline".format(name))
        entry = subcase.record_for_package(sub_package)
        check(entry is not None and entry["attempts"] == 1 and
              entry["next_attempt_at"] == scheduled,
              "{} early refresh changed persisted schedule".format(name))
        fixture.server.status = 200
        fixture.server.extra_headers = {}
        fixture.server.extra_header_items = []
        if local_backoff or server_deadline is not None:
            make_queue_due(subcase, sub_package)
        else:
            wait = max(0.0, scheduled - time.time() + 0.3)
            if wait > 0:
                time.sleep(wait)
        late = subcase.run(["--summary"], timeout=10)
        check(late.rc == 0, "{} late summary failed: {}".format(name, late.output))
        check(fixture.server.request_count(sub_package) == 2,
              "{} record was not retried after deadline".format(name))
        check(subcase.record_paths() == [], "{} queue did not clear".format(name))
        records = fixture.server.snapshot_requests()
        check([record["response_status"] for record in records] == [status, 200],
              "{} unexpected status sequence".format(name))
        validate_request(records[-1], HASH_A, sub_package)

    retry_after_subcase("retry_after_seconds", 429,
                        headers={"rEtRy-AfTeR": "2"}, min_wait=2.0,
                        max_deadline_wait=4.0)
    date_target = int(time.time()) + 3
    retry_after_subcase("retry_after_date", 503,
                        headers={"Retry-After": email.utils.formatdate(date_target, usegmt=True)},
                        min_wait=2.0, max_deadline_wait=6.0,
                        server_deadline=date_target)
    retry_after_subcase("retry_after_duplicate", 429,
                        header_items=[("Retry-After", "1"), ("Retry-After", "bogus"),
                                      ("Retry-After", "3")],
                        min_wait=3.0, max_deadline_wait=5.0)
    retry_after_subcase("retry_after_zero", 429,
                        headers={"Retry-After": "0"}, min_wait=1.0,
                        max_deadline_wait=4.0)
    long_target = int(time.time()) + 50000
    retry_after_subcase("retry_after_long_date", 429,
                        headers={"Retry-After": email.utils.formatdate(long_target, usegmt=True)},
                        min_wait=10.0, max_deadline_wait=50100.0,
                        server_deadline=long_target)
    expired_value = email.utils.formatdate(time.time() - 120, usegmt=True)
    for name, value in [
        ("retry_after_invalid", "not-a-date"),
        ("retry_after_bad_weekday_month", "Bad, 01 JanXYZ 2099 00:00:00 GMT"),
        ("retry_after_expired", expired_value),
        ("retry_after_overflow", "9" * 40),
    ]:
        retry_after_subcase(name, 503, headers={"Retry-After": value},
                            local_backoff=True, min_wait=30.0,
                            max_deadline_wait=38.0)
    log_scenario("retry_after_403", requests=fixture.server.request_count())


def response_body_case(fixture):
    case = fixture.case("response-body")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    for index, (status, size, chunked) in enumerate([
        (200, 16384, False), (200, 16385, True), (200, 131072, True),
        (422, 16384, False), (422, 16385, True),
        (500, 131072, True), (429, 131072, True),
    ]):
        package = "body-pkg-{}".format(index)
        fixture.server.reset_requests()
        fixture.server.status = status
        fixture.server.response_body = b"x" * size
        fixture.server.chunk_size = 4096 if chunked else 0
        case.seed_records([queue_entry("body-entry-{}".format(index), package,
                                       endpoint)])
        result = case.run(["--summary"], timeout=12)
        check(result.rc == 0, "body case {} summary failed: {}".format(index, result.output))
        check(fixture.server.request_count(package) == 1,
              "body case {} must send once".format(index))
        validate_request(fixture.server.requests[0], HASH_A, package)
        if 200 <= status < 300:
            check(case.record_paths() == [],
                  "2xx body case {} must clear record".format(index))
        elif status in (422,):
            check(case.record_paths() == [], "422 must leave main queue")
            check(any(read_record(path)["package"] == package
                      for path in case.rejected_paths()),
                  "422 body case must quarantine record")
        else:
            entry = case.record_for_package(package)
            check(entry is not None and entry["attempts"] == 1,
                  "retryable body case {} must retain record".format(index))
            # Move it out of the way for the next subcase.
            for path in list(case.record_paths()):
                if read_record(path)["package"] == package:
                    path.unlink()
    # Truncated 200 response body behaves as retryable transport failure.
    package = "truncated-pkg"
    fixture.server.reset_requests()
    fixture.server.status = 200
    fixture.server.response_body = b"y" * 4096
    fixture.server.declared_body_length = 163840
    fixture.server.chunk_size = 0
    case.seed_records([queue_entry("truncated-entry", package, endpoint)])
    result = case.run(["--summary"], timeout=12)
    check(result.rc == 0, "truncated summary failed: " + result.output)
    entry = case.record_for_package(package)
    check(entry is not None and entry["attempts"] == 1,
          "truncated response must retain record with attempts=1")
    for path in list(case.record_paths()):
        if read_record(path)["package"] == package:
            path.unlink()
    log_scenario("response_body", requests=fixture.server.request_count())


def migration_case(fixture):
    case = fixture.case("migration")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    unrelated_endpoint = fixture.server.url(host="127.0.0.1")
    legacy_main = [
        queue_entry("legacy-main-one", "legacy-main-pkg", endpoint,
                    attempts=2, next_attempt_at=4102444800, device_hash=OLD_HASH_A,
                    hash_version=0),
        queue_entry("legacy-prod-old", "legacy-prod-pkg",
                    "https://stats.cardputer.cc/v1/installations",
                    attempts=1, next_attempt_at=4102444800,
                    device_hash=OLD_HASH_A, hash_version=0),
    ]
    case.seed_legacy_queue(legacy_main)
    staged_dir = case.staged_dir()
    write_bytes(staged_dir / "notes.txt", b"keep")
    write_bytes(staged_dir / "partial-event.json.tmp.1.0", b"{\"partial\":")
    write_bytes(staged_dir / "bad-event.json", b"{\"schema_version\":1,\"entries\":[")
    case.seed_staged("staged-new", queue_entry(
        "staged-new", "staged-pkg", endpoint, attempts=0, next_attempt_at=0))
    case.seed_staged("staged-dup", queue_entry(
        "staged-dup", "legacy-main-pkg", endpoint, attempts=0, next_attempt_at=0,
        device_hash=OLD_HASH_A, hash_version=0))

    # Migrate without matching the entries: run summary against an endpoint the
    # records are not bound to.  Migration must create independent files,
    # preserve all fields, remove only confirmed old files, and leave unrelated
    # staged files untouched.
    result = case.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_URL": unrelated_endpoint})
    check(result.rc == 0, "migration summary failed: " + result.output)
    check(not (case.state / "install-reports.json").exists(),
          "legacy aggregate main queue must be removed after confirmed migration")
    check(not (staged_dir / "staged-new.json").exists() and
          not (staged_dir / "staged-dup.json").exists(),
          "valid legacy staged files must be removed after migration")
    check((staged_dir / "notes.txt").read_bytes() == b"keep" and
          (staged_dir / "partial-event.json.tmp.1.0").read_bytes() == b"{\"partial\":" and
          (staged_dir / "bad-event.json").read_bytes() ==
          b"{\"schema_version\":1,\"entries\":[",
          "unrelated/invalid staged files must be preserved")
    entries = {e["id"]: e for e in case.queue_entries()}
    check(set(entries.keys()) == {"legacy-main-one", "legacy-prod-old", "staged-new"},
          "migrated record set mismatch: {}".format(sorted(entries.keys())))
    check(entries["legacy-main-one"]["device_hash"] == OLD_HASH_A and
          entries["legacy-main-one"]["attempts"] == 2 and
          entries["legacy-main-one"]["next_attempt_at"] == 4102444800 and
          "hash_version" not in entries["legacy-main-one"],
          "legacy main fields must be preserved exactly")
    check(entries["legacy-prod-old"]["endpoint"] ==
          "https://stats.cardputer.cc/v1/installations" and
          entries["legacy-prod-old"]["device_hash"] == OLD_HASH_A and
          "hash_version" not in entries["legacy-prod-old"],
          "legacy old endpoint/hash isolation must be preserved")
    check(entries["staged-new"]["hash_version"] == 1 and
          entries["staged-new"]["endpoint"] == endpoint,
          "staged v1 fields must be preserved")
    check(fixture.server.request_count() == 0,
          "migration must not send records bound to another endpoint")
    for path in case.record_paths():
        check(stat.S_IMODE(path.stat().st_mode) == 0o600,
              "migrated per-record file mode must be 0600")
        check(path.name == read_record(path)["id"] + ".json",
              "migrated filename must match event id")

    # Deliver the migrated local records; old-hash local entry is allowed for
    # non-production endpoints, production legacy entry remains unsent/preserved.
    make_queue_due(case, "legacy-main-pkg")
    result = case.run(["--summary"])
    check(result.rc == 0, "migration delivery summary failed: " + result.output)
    delivered = {json.loads(r["body"].decode())["package"]
                 for r in fixture.server.requests}
    check(delivered == {"legacy-main-pkg", "staged-pkg"},
          "unexpected migrated deliveries: {}".format(delivered))
    remaining = case.queue_entries()
    check(len(remaining) == 1 and remaining[0]["id"] == "legacy-prod-old",
          "production legacy unsendable record must be preserved untouched")
    for record in fixture.server.snapshot_requests():
        validate_request(record, OLD_HASH_A if json.loads(
            record["body"].decode())["package"] == "legacy-main-pkg" else HASH_A,
            json.loads(record["body"].decode())["package"])

    # Interrupted migration: pre-existing per-record file is not overwritten;
    # remaining legacy entries still migrate.
    interrupt = fixture.case("migration-interrupt")
    reset_server(fixture, 200)
    preexisting = queue_entry("legacy-main-one", "legacy-main-pkg", endpoint,
                              attempts=2, next_attempt_at=4102444800,
                              device_hash=OLD_HASH_A, hash_version=0)
    interrupt.seed_records([preexisting])
    pre_text = (interrupt.queue_dir() / "legacy-main-one.json").read_text()
    interrupt.seed_legacy_queue([
        preexisting,
        queue_entry("legacy-second", "legacy-second-pkg", endpoint,
                    attempts=0, next_attempt_at=0),
    ])
    result = interrupt.run(["--summary"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_URL": unrelated_endpoint})
    check(result.rc == 0, "interrupted migration summary failed: " + result.output)
    check(not (interrupt.state / "install-reports.json").exists(),
          "interrupt legacy main must clear after all records persisted")
    check((interrupt.queue_dir() / "legacy-main-one.json").read_text() == pre_text,
          "pre-existing migrated record must not be overwritten")
    ids = {entry["id"] for entry in interrupt.queue_entries()}
    check({"legacy-main-one", "legacy-second"} <= ids,
          "remaining legacy entry must migrate: {}".format(ids))
    log_scenario("migration", remaining=len(case.queue_entries()))


def storage_isolation_case(fixture):
    case = fixture.case("storage-isolation")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    case.seed_records([queue_entry("valid-entry", "valid-pkg", endpoint)])
    qdir = case.queue_dir()
    bad_bytes = b"{\"schema_version\":1,\"entries\":["
    (qdir / "corrupt-id.json").write_bytes(bad_bytes)
    outside = case.directory / "outside.json"
    outside.write_text(json.dumps(envelope(queue_entry("outside", "out-pkg", endpoint))),
                       encoding="utf-8")
    os.symlink(outside, qdir / "symlink-id.json")
    (qdir / ".hidden.tmp.1").write_text("partial", encoding="utf-8")
    (qdir / "notes.txt").write_text("keep", encoding="utf-8")
    (qdir / "dir-id.json").mkdir()
    # Corrupt legacy main preserved with no request/overwrite.
    corrupt_legacy_case = fixture.case("corrupt-legacy")
    reset_server(fixture, 200)
    corrupt_bytes = b"{\"schema_version\":1,\"entries\":[\n"
    (corrupt_legacy_case.state / "install-reports.json").write_bytes(corrupt_bytes)
    corrupt_legacy_case.set_dpkg({"corrupt-pkg": "1.0.0"})
    result = corrupt_legacy_case.finalize(
        "tx-corrupt", action="install", package="corrupt-pkg", expected="1.0.0",
        app_snapshot=corrupt_legacy_case.app_snapshot(package="corrupt-pkg",
                                                      version="1.0.0"))
    check(result.rc == 0, "install with corrupt legacy queue must succeed: " + result.output)
    check((corrupt_legacy_case.state / "install-reports.json").read_bytes() == corrupt_bytes,
          "corrupt legacy queue must not be overwritten or cleared")
    result = corrupt_legacy_case.run(["--summary"])
    check(result.rc == 0, "summary with corrupt legacy queue failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "corrupt legacy queue must pause sends and preserve data")
    check((corrupt_legacy_case.state / "install-reports.json").read_bytes() == corrupt_bytes,
          "corrupt legacy queue must remain intact after summary")

    # Corrupt per-record file is quarantined, symlink/temp/unrelated ignored.
    # Use timer tick with isolated fake systemctl so self-stop is observable.
    timer_log = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", timer_log)
    result = case.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)})
    check(result.rc == 0, "storage isolation tick failed: " + result.output)
    check(case.record_paths() == [],
          "valid due record should deliver and corrupt record quarantine: files={} entries={} requests={} out={}".format(
              [p.name for p in case.record_paths()], case.queue_entries(),
              fixture.server.request_count(), result.output))
    check(not (qdir / "corrupt-id.json").exists(),
          "corrupt per-record file must leave main queue")
    rejected = case.rejected_paths()
    check(any(path.name == "corrupt-id.json" and path.read_bytes() == bad_bytes
              for path in rejected),
          "corrupt record bytes must be preserved in rejected quarantine")
    check((qdir / "symlink-id.json").is_symlink(),
          "symlink must be rejected without following or deleting")
    check((qdir / ".hidden.tmp.1").read_text() == "partial" and
          (qdir / "notes.txt").read_text() == "keep" and
          (qdir / "dir-id.json").is_dir(),
          "temp/unrelated/non-regular entries must be preserved")
    check("install-report" in diagnostics_text(case),
          "corrupt quarantine must write a redacted diagnostic")
    check(calls_stop_only(read_lines(timer_log)),
          "tick must stop timer after queue has no matching retryable work")

    # First-enqueue lock conflict: finalize waits bounded ~200ms and still
    # persists reliably as an independent atomic file; no aggregate/staged.
    lock_case = fixture.case("first-enqueue-lock")
    reset_server(fixture, 200)
    lock_case.set_dpkg({"lock-pkg": "1.0.0"})
    lock_fd = os.open(str(lock_case.state / "install-reports.lock"),
                      os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        started = time.monotonic()
        result = lock_case.finalize(
            "tx-lock", action="install", package="lock-pkg", expected="1.0.0",
            app_snapshot=lock_case.app_snapshot(package="lock-pkg", version="1.0.0"))
        elapsed = time.monotonic() - started
        check(result.rc == 0, "lock conflict install failed: " + result.output)
        check(elapsed >= 0.15 and elapsed < 1.5,
              "first enqueue lock wait must be bounded around 200ms, took {:.2f}s".format(
                  elapsed))
        check(len(lock_case.record_paths()) == 1,
              "lock conflict must persist an independent record file")
        check(not (lock_case.state / "install-reports.json").exists() and
              not lock_case.staged_dir().exists(),
              "lock conflict must not create aggregate/staged storage")
        entry = read_record(lock_case.record_paths()[0])
        check(entry["package"] == "lock-pkg" and entry["attempts"] == 0,
              "independent record must be valid and unmodified")
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    wait_for_delivery(lock_case, fixture.server, "lock-pkg", timeout=10)
    log_scenario("storage_isolation", rejected=len(rejected))


def storage_edge_cases(fixture):
    # Directory symlinks are refused for the queue, legacy staged directory
    # and rejected quarantine directory: external records are never delivered,
    # migrated, quarantined or deleted.
    reset_server(fixture, 200)
    endpoint = fixture.server.url()

    external_queue = fixture.case("storage-queue-symlink")
    ext_dir = external_queue.directory / "external-queue"
    ext_dir.mkdir(parents=True, exist_ok=True)
    ext_record = ext_dir / "external-id.json"
    write_record_atomic(
        ext_record, queue_entry("external-id", "external-pkg", endpoint))
    ext_bytes = ext_record.read_bytes()
    os.symlink(ext_dir, external_queue.queue_dir())
    ext_log = external_queue.directory / "systemctl.log"
    ext_fake = write_fake_systemctl(
        external_queue.directory / "fake-systemctl", ext_log)
    result = external_queue.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(ext_fake)})
    check(result.rc == 0, "queue symlink tick failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "queue directory symlink must not deliver external records")
    check(ext_record.read_bytes() == ext_bytes,
          "queue directory symlink target record must stay untouched")
    check(read_lines(ext_log) == [],
          "queue directory symlink must not stop the timer")
    check("install-report" in diagnostics_text(external_queue),
          "queue directory symlink must emit a redacted diagnostic")

    external_staged = fixture.case("storage-staged-symlink")
    ext_staged_dir = external_staged.directory / "external-staged"
    ext_staged_dir.mkdir(parents=True, exist_ok=True)
    ext_staged_record = ext_staged_dir / "staged-external.json"
    write_record_atomic(
        ext_staged_record,
        queue_entry("staged-external", "staged-external-pkg", endpoint))
    ext_staged_bytes = ext_staged_record.read_bytes()
    os.symlink(ext_staged_dir, external_staged.staged_dir())
    staged_log = external_staged.directory / "systemctl.log"
    staged_fake = write_fake_systemctl(
        external_staged.directory / "fake-systemctl", staged_log)
    result = external_staged.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(staged_fake)})
    check(result.rc == 0, "staged symlink tick failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "staged directory symlink must not migrate/send external records")
    check(ext_staged_record.read_bytes() == ext_staged_bytes,
          "staged directory symlink target must stay untouched")
    check(read_lines(staged_log) == [],
          "staged directory symlink must not stop the timer")
    check("install-report" in diagnostics_text(external_staged),
          "staged directory symlink must emit a redacted diagnostic")

    external_rejected = fixture.case("storage-rejected-symlink")
    ext_rejected_dir = external_rejected.directory / "external-rejected"
    ext_rejected_dir.mkdir(parents=True, exist_ok=True)
    sentinel = ext_rejected_dir / "sentinel.txt"
    sentinel.write_text("keep", encoding="utf-8")
    rejected_qdir = external_rejected.queue_dir()
    rejected_qdir.mkdir(parents=True, exist_ok=True)
    corrupt_path = rejected_qdir / "corrupt-id.json"
    corrupt_bytes = b"{\"schema_version\":1,\"entries\":["
    corrupt_path.write_bytes(corrupt_bytes)
    os.chmod(corrupt_path, 0o600)
    os.symlink(ext_rejected_dir, external_rejected.rejected_dir())
    rejected_log = external_rejected.directory / "systemctl.log"
    rejected_fake = write_fake_systemctl(
        external_rejected.directory / "fake-systemctl", rejected_log)
    result = external_rejected.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(rejected_fake)})
    check(result.rc == 0, "rejected symlink tick failed: " + result.output)
    check(corrupt_path.read_bytes() == corrupt_bytes,
          "corrupt record must be preserved when rejected dir is a symlink")
    check((ext_rejected_dir / "sentinel.txt").read_text(encoding="utf-8") == "keep" and
          not (ext_rejected_dir / "corrupt-id.json").exists(),
          "rejected directory symlink target must stay untouched")
    check(read_lines(rejected_log) == [],
          "quarantine failure must not stop the timer")
    check("install-report" in diagnostics_text(external_rejected),
          "quarantine refusal must emit a redacted diagnostic")

    # Non-regular staged/rejected directory placeholders are also refused.
    regular_staged = fixture.case("storage-staged-nonregular")
    regular_staged.staged_dir().write_text("not a directory", encoding="utf-8")
    result = regular_staged.run(["--summary"])
    check(result.rc == 0, "staged non-regular summary failed: " + result.output)
    check(regular_staged.staged_dir().read_text(encoding="utf-8") == "not a directory",
          "non-directory staged path must be preserved")
    check(fixture.server.request_count() == 0,
          "non-directory staged path must not send/write records")

    regular_rejected = fixture.case("storage-rejected-nonregular")
    rq = regular_rejected.queue_dir()
    rq.mkdir(parents=True, exist_ok=True)
    rcorrupt = rq / "corrupt-id.json"
    rcorrupt.write_bytes(corrupt_bytes)
    os.chmod(rcorrupt, 0o600)
    regular_rejected.rejected_dir().write_text("not a directory", encoding="utf-8")
    result = regular_rejected.run(["--summary"])
    check(result.rc == 0, "rejected non-regular summary failed: " + result.output)
    check(rcorrupt.read_bytes() == corrupt_bytes,
          "corrupt record must be preserved when rejected path is non-regular")
    check(regular_rejected.rejected_dir().read_text(encoding="utf-8") == "not a directory",
          "non-directory rejected path must be preserved")

    # A single unreadable queue file keeps that record and the timer active
    # with a redacted diagnostic while all other normal records still deliver;
    # once readable it recovers and delivers without resending the others.
    unreadable = fixture.case("storage-unreadable")
    reset_server(fixture, 200)
    unreadable_pkg = "unreadable-single-pkg"
    unreadable.seed_records([
        queue_entry("normal-one-id", "normal-one-pkg", endpoint),
        queue_entry("normal-two-id", "normal-two-pkg", endpoint),
        queue_entry("locked-id", unreadable_pkg, endpoint),
    ])
    locked_path = unreadable.queue_dir() / "locked-id.json"
    if unreadable_file_fault_enforceable(locked_path):
        os.chmod(locked_path, 0)
        unreadable_log = unreadable.directory / "systemctl.log"
        unreadable_fake = write_fake_systemctl(
            unreadable.directory / "fake-systemctl", unreadable_log)
        unreadable_env = {
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(unreadable_fake)}
        result = unreadable.run(["--install-report-tick"], extra_env=unreadable_env)
        check(result.rc == 0, "unreadable tick failed: " + result.output)
        check(fixture.server.request_count("normal-one-pkg") == 1 and
              fixture.server.request_count("normal-two-pkg") == 1,
              "single unreadable record must not block other normal records")
        check(fixture.server.request_count(unreadable_pkg) == 0 and
              locked_path.exists() and
              stat.S_IMODE(locked_path.stat().st_mode) == 0,
              "unreadable record must be preserved untouched")
        check(read_lines(unreadable_log) == [],
              "unreadable single record must keep the timer active")
        check("install-report" in diagnostics_text(unreadable),
              "unreadable record must leave a redacted diagnostic")
        os.chmod(locked_path, 0o600)
        result = unreadable.run(["--install-report-tick"], extra_env=unreadable_env)
        check(result.rc == 0, "unreadable recovery tick failed: " + result.output)
        check(fixture.server.request_count(unreadable_pkg) == 1,
              "readable record must deliver after recovery")
        check(fixture.server.request_count("normal-one-pkg") == 1 and
              fixture.server.request_count("normal-two-pkg") == 1,
              "recovery tick must not resend already delivered records")
        check(unreadable.record_paths() == [],
              "recovered tick must drain all records")
        check(read_lines(unreadable_log) ==
              ["--user --no-block stop appstore.timer"],
              "recovered tick must stop the timer once: {}".format(
                  read_lines(unreadable_log)))
    else:
        print("SCENARIO storage_unreadable_skipped permission not enforceable uid={}".format(
            os.geteuid()))
        log_scenario("storage_unreadable_skipped",
                     reason="unreadable_permission_fault_not_enforceable",
                     uid=os.geteuid())

    # Legacy aggregate migration write failure preserves the old source (no
    # send/duplicate); after the directory becomes writable it migrates and
    # delivers exactly once.
    migration_fault = fixture.case("storage-legacy-migration-fault")
    reset_server(fixture, 200)
    legacy_pkg = "legacy-migration-fault-pkg"
    legacy_entry = queue_entry("legacy-migration-fault-id", legacy_pkg, endpoint)
    migration_fault.seed_legacy_queue([legacy_entry])
    legacy_path = migration_fault.state / "install-reports.json"
    legacy_bytes = legacy_path.read_bytes()
    migration_qdir = migration_fault.queue_dir()
    migration_qdir.mkdir(parents=True, exist_ok=True)
    if readonly_directory_fault_enforceable(migration_qdir):
        saved_mode = stat.S_IMODE(migration_qdir.stat().st_mode)
        fault = ReadOnlyDirFault(migration_qdir)
        migration_log = migration_fault.directory / "systemctl.log"
        migration_fake = write_fake_systemctl(
            migration_fault.directory / "fake-systemctl", migration_log)
        migration_env = {
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(migration_fake)}
        fault.make_readonly()
        try:
            result = migration_fault.run(
                ["--install-report-tick"], extra_env=migration_env)
        finally:
            fault.cleanup()
            os.chmod(migration_qdir, saved_mode)
        check(result.rc == 0,
              "legacy migration fault tick failed: " + result.output)
        check(legacy_path.read_bytes() == legacy_bytes,
              "failed migration must preserve legacy source bytes")
        check(migration_fault.record_paths() == [] and
              fixture.server.request_count() == 0,
              "failed migration must not publish partial/send records")
        check(read_lines(migration_log) == [],
              "failed migration must not stop the timer")
        result = migration_fault.run(
            ["--install-report-tick"], extra_env=migration_env)
        check(result.rc == 0, "legacy migration recovery failed: " + result.output)
        check(not legacy_path.exists(),
              "successful recovery must remove confirmed legacy source")
        check(fixture.server.request_count(legacy_pkg) == 1,
              "migrated legacy record must deliver exactly once")
        check(migration_fault.record_paths() == [],
              "migrated queue must drain")
        check(read_lines(migration_log) ==
              ["--user --no-block stop appstore.timer"],
              "migration recovery must stop the timer once: {}".format(
                  read_lines(migration_log)))
    else:
        print("SCENARIO storage_migration_fault_skipped permission not enforceable uid={}".format(
            os.geteuid()))
        log_scenario("storage_migration_fault_skipped",
                     reason="readonly_permission_fault_not_enforceable",
                     uid=os.geteuid())
    log_scenario("storage_edge_cases", requests=fixture.server.request_count())


def calls_stop_only(lines):
    return bool(lines) and all(line == "--user --no-block stop appstore.timer"
                               for line in lines)


def timer_core_case(fixture):
    case = fixture.case("timer-core")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    timer_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}

    # Boot empty scan stops the timer exactly once.
    empty = fixture.case("timer-empty")
    empty_log = empty.directory / "systemctl.log"
    empty_fake = write_fake_systemctl(empty.directory / "fake-systemctl", empty_log)
    result = empty.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(empty_fake)})
    check(result.rc == 0, "empty tick failed: " + result.output)
    calls = read_lines(empty_log)
    check(calls == ["--user --no-block stop appstore.timer"],
          "boot empty tick must stop timer once, got {}".format(calls))
    check(empty.record_paths() == [], "empty tick must not create records")

    # Finalize persists first, immediately notifies restart, and does not send
    # or wait for network.
    case.set_dpkg({"timer-pkg": "1.0.0"})
    fixture.server.delay = 3.0
    started = time.monotonic()
    result = case.finalize(
        "tx-timer", action="install", package="timer-pkg", expected="1.0.0",
        app_snapshot=case.app_snapshot(package="timer-pkg", version="1.0.0"),
        extra_env=timer_env)
    elapsed = time.monotonic() - started
    check(result.rc == 0, "timer finalize failed: " + result.output)
    check(elapsed < 0.8,
          "timer finalize must not wait for network, took {:.2f}s".format(elapsed))
    check(len(case.record_paths()) == 1,
          "timer finalize must persist one independent record")
    timer_uuid = app_uuid_for_package("timer-pkg")
    check(case.record_paths()[0].name == timer_uuid + ".json",
          "timer finalize record filename must be <app-uuid>.json: {}".format(
              case.record_paths()[0].name))
    entry = read_record(case.record_paths()[0])
    check(entry["package"] == "timer-pkg" and entry["attempts"] == 0,
          "record must be persisted before delivery")
    check(entry["id"] == timer_uuid and entry["uuid"] == timer_uuid,
          "record id/uuid must equal the snapshot application uuid: {}".format(entry))
    check(entry["hash_version"] == 1 and entry["endpoint"] == endpoint,
          "record fields mismatch")
    calls = read_lines(log_path)
    check(calls == ["--user --no-block restart appstore.timer"],
          "finalize must notify systemd restart with fixed argv, got {}".format(calls))
    time.sleep(0.4)
    check(fixture.server.request_count("timer-pkg") == 0,
          "timer-managed finalize must not let CLI/UI send in parallel")
    check(read_record(case.record_paths()[0])["attempts"] == 0,
          "record must remain untouched before tick")

    # Tick sends due record, deletes immediately, then stops timer.
    fixture.server.delay = 0.0
    result = case.run(["--install-report-tick"], extra_env=timer_env)
    check(result.rc == 0, "timer tick failed: " + result.output)
    wait_for_request(fixture.server, package="timer-pkg")
    validate_request(fixture.server.requests[-1], HASH_A, "timer-pkg",
                     timer_uuid)
    check(case.record_paths() == [], "tick must delete delivered record")
    calls = read_lines(log_path)
    check(calls == ["--user --no-block restart appstore.timer",
                    "--user --no-block stop appstore.timer"],
          "tick must stop timer after queue drain, got {}".format(calls))

    # Mixed failure: invalid/permanent, retry backoff, and successes in one
    # tick; only 2xx truly deletes; permanent goes to rejected quarantine;
    # future retry record prevents stop and is not resent before deadline.
    mixed = fixture.case("timer-mixed")
    mixed_log = mixed.directory / "systemctl.log"
    mixed_fake = write_fake_systemctl(mixed.directory / "fake-systemctl", mixed_log)
    mixed_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(mixed_fake)}
    packages = ["mix-ok-1", "mix-bad-400", "mix-retry-500", "mix-ok-2", "mix-ok-3"]
    reset_server(fixture, 200)

    def mixed_status(method, path, body):
        parsed = json.loads(body.decode("utf-8"))
        if parsed["package"] == "mix-bad-400":
            return 400
        if parsed["package"] == "mix-retry-500":
            return 500
        return 200

    fixture.server.status = mixed_status
    mixed.seed_records([
        queue_entry("mix-ok-1-id", packages[0], endpoint),
        queue_entry("mix-bad-400-id", packages[1], endpoint),
        queue_entry("mix-retry-500-id", packages[2], endpoint),
        queue_entry("mix-ok-2-id", packages[3], endpoint),
        queue_entry("mix-ok-3-id", packages[4], endpoint),
    ])
    result = mixed.run(["--install-report-tick"], extra_env=mixed_env, timeout=15)
    check(result.rc == 0, "mixed tick failed: " + result.output)
    for package in packages:
        check(fixture.server.request_count(package) == 1,
              "mixed tick must attempt each due record once: " + package)
    remaining = mixed.queue_entries()
    check(len(remaining) == 1 and remaining[0]["package"] == "mix-retry-500",
          "only retryable 500 record must remain: {}".format(remaining))
    retry_entry = remaining[0]
    check(retry_entry["attempts"] == 1,
          "500 retry attempt must be persisted")
    scheduled = retry_entry["next_attempt_at"]
    record = [r for r in fixture.server.snapshot_requests()
              if json.loads(r["body"].decode())["package"] == "mix-retry-500"][-1]
    check_production_backoff_deadline(
        scheduled, record["received_wall"], time.time(), 1, "mixed 500")
    rejected = mixed.rejected_paths()
    check(len(rejected) == 1 and read_record(rejected[0])["package"] == "mix-bad-400",
          "400 record must be quarantined in rejected")
    check(read_lines(mixed_log) == [],
          "future retry deadline must prevent timer stop, got {}".format(
              read_lines(mixed_log)))
    # Immediate second tick must not resend before deadline and must not stop.
    result = mixed.run(["--install-report-tick"], extra_env=mixed_env, timeout=15)
    check(result.rc == 0, "mixed early tick failed: " + result.output)
    check(fixture.server.request_count("mix-retry-500") == 1,
          "future retry must not resend before deadline")
    check(read_lines(mixed_log) == [],
          "future deadline still must not stop timer")
    # Make retry due and succeed: record deletes and timer stops.
    fixture.server.status = 200
    make_queue_due(mixed, "mix-retry-500")
    result = mixed.run(["--install-report-tick"], extra_env=mixed_env, timeout=15)
    check(result.rc == 0, "mixed recovery tick failed: " + result.output)
    check(fixture.server.request_count("mix-retry-500") == 2,
          "due retry must be sent again")
    validate_request(fixture.server.requests[-1], HASH_A, "mix-retry-500")
    check(mixed.record_paths() == [], "recovered record must be deleted")
    check(read_lines(mixed_log) == ["--user --no-block stop appstore.timer"],
          "timer must stop after final recovery, got {}".format(
              read_lines(mixed_log)))

    # Unrelated/unsendable files do not cause timer spin or requests.
    quiet = fixture.case("timer-quiet")
    reset_server(fixture, 200)
    quiet_log = quiet.directory / "systemctl.log"
    quiet_fake = write_fake_systemctl(quiet.directory / "fake-systemctl", quiet_log)
    quiet_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(quiet_fake)}
    quiet.seed_records([
        queue_entry("other-endpoint-id", "other-endpoint-pkg",
                    fixture.server.url(host="127.0.0.1")),
        queue_entry("production-old-id", "production-old-pkg",
                    "https://stats.cardputer.cc/v1/installations",
                    device_hash=OLD_HASH_A, hash_version=0),
    ])
    qdir = quiet.queue_dir()
    write_bytes(qdir / "notes.txt", b"keep")
    write_bytes(qdir / ".tmp.partial", b"{")
    result = quiet.run(["--install-report-tick"], extra_env=quiet_env)
    check(result.rc == 0, "quiet tick failed: " + result.output)
    check(fixture.server.request_count() == 0,
          "nonmatching/unsendable records must not trigger HTTP requests")
    check(len(quiet.record_paths()) == 2,
          "unrelated/unsendable records must be preserved")
    check(read_lines(quiet_log) == ["--user --no-block stop appstore.timer"],
          "tick must stop timer when only unrelated/unsendable files remain")

    # Empty-queue refreshes (--summary / --sync) and queues containing only
    # unrelated/unsendable files must not notify/wake the timer at all.
    refresh_empty = fixture.case("timer-refresh-empty")
    reset_server(fixture, 200)
    refresh_empty_log = refresh_empty.directory / "systemctl.log"
    refresh_empty_fake = write_fake_systemctl(
        refresh_empty.directory / "fake-systemctl", refresh_empty_log)
    refresh_empty.queue_dir().mkdir(parents=True, exist_ok=True)
    refresh_empty_env = {
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(refresh_empty_fake)}
    result = refresh_empty.run(["--summary"], extra_env=refresh_empty_env)
    check(result.rc == 0, "empty refresh summary failed: " + result.output)
    check(read_lines(refresh_empty_log) == [],
          "empty queue summary must not wake timer, got {}".format(
              read_lines(refresh_empty_log)))
    result = refresh_empty.run(["--sync"], extra_env=refresh_empty_env, timeout=15)
    check(result.rc == 0, "empty refresh sync failed: " + result.output)
    check(read_lines(refresh_empty_log) == [],
          "empty queue sync must not wake timer, got {}".format(
              read_lines(refresh_empty_log)))
    check(fixture.server.request_count() == 0,
          "empty refresh must not send requests")

    refresh_quiet = fixture.case("timer-refresh-quiet")
    reset_server(fixture, 200)
    refresh_quiet_log = refresh_quiet.directory / "systemctl.log"
    refresh_quiet_fake = write_fake_systemctl(
        refresh_quiet.directory / "fake-systemctl", refresh_quiet_log)
    refresh_quiet_env = {
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(refresh_quiet_fake)}
    refresh_quiet.seed_records([
        queue_entry("refresh-other-endpoint", "refresh-other-pkg",
                    fixture.server.url(host="127.0.0.1")),
        queue_entry("refresh-prod-old", "refresh-prod-pkg",
                    "https://stats.cardputer.cc/v1/installations",
                    device_hash=OLD_HASH_A, hash_version=0),
    ])
    (refresh_quiet.queue_dir() / "notes.txt").write_text("keep", encoding="utf-8")
    result = refresh_quiet.run(["--summary"], extra_env=refresh_quiet_env)
    check(result.rc == 0, "quiet refresh summary failed: " + result.output)
    check(read_lines(refresh_quiet_log) == [],
          "only unrelated/unsendable records must not wake timer, got {}".format(
              read_lines(refresh_quiet_log)))
    check(fixture.server.request_count() == 0 and
          len(refresh_quiet.record_paths()) == 2,
          "quiet refresh must not send or alter unrelated records")

    # A refresh that only sees a future backoff deadline uses start (no-op on
    # an active timer) instead of restart, so frequent refreshes do not reset
    # the timer or push the existing retry task out.
    refresh_future = fixture.case("timer-refresh-future")
    reset_server(fixture, 200)
    future_pkg = "timer-future-refresh-pkg"
    future_deadline = int(time.time()) + 300
    refresh_future.seed_records([
        queue_entry("timer-future-id", future_pkg, fixture.server.url(),
                    attempts=1, next_attempt_at=future_deadline)
    ])
    future_log = refresh_future.directory / "systemctl.log"
    future_fake = write_fake_systemctl(
        refresh_future.directory / "fake-systemctl", future_log)
    future_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(future_fake)}
    for _ in range(3):
        result = refresh_future.run(["--summary"], extra_env=future_env)
        check(result.rc == 0, "future refresh summary failed: " + result.output)
    future_calls = read_lines(future_log)
    check(future_calls and all(
        line == "--user --no-block start appstore.timer" for line in future_calls),
          "future-only refresh must use start (not restart): {}".format(
              future_calls))
    check(fixture.server.request_count(future_pkg) == 0,
          "future retry must not be sent by refresh")
    future_entry = refresh_future.record_for_package(future_pkg)
    check(future_entry is not None and
          future_entry["attempts"] == 1 and
          future_entry["next_attempt_at"] == future_deadline,
          "future retry schedule must stay untouched: {}".format(future_entry))

    # Recoverable legacy main queue still wakes the timer with restart; tick
    # migrates it and delivers once.
    refresh_legacy = fixture.case("timer-refresh-legacy")
    reset_server(fixture, 200)
    legacy_refresh_pkg = "timer-legacy-refresh-pkg"
    refresh_legacy.seed_legacy_queue([
        queue_entry("timer-legacy-refresh-id", legacy_refresh_pkg,
                    fixture.server.url())
    ])
    legacy_refresh_log = refresh_legacy.directory / "systemctl.log"
    legacy_refresh_fake = write_fake_systemctl(
        refresh_legacy.directory / "fake-systemctl", legacy_refresh_log)
    legacy_refresh_env = {
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(legacy_refresh_fake)}
    result = refresh_legacy.run(["--summary"], extra_env=legacy_refresh_env)
    check(result.rc == 0, "legacy refresh summary failed: " + result.output)
    check(read_lines(legacy_refresh_log) ==
          ["--user --no-block restart appstore.timer"],
          "recoverable legacy queue must notify restart: {}".format(
              read_lines(legacy_refresh_log)))
    check(fixture.server.request_count() == 0,
          "timer-managed refresh must only notify the timer")
    result = refresh_legacy.run(["--install-report-tick"],
                                extra_env=legacy_refresh_env)
    check(result.rc == 0, "legacy recovery tick failed: " + result.output)
    check(fixture.server.request_count(legacy_refresh_pkg) == 1,
          "legacy queue must deliver once after tick")
    check(not (refresh_legacy.state / "install-reports.json").exists() and
          refresh_legacy.record_paths() == [],
          "legacy queue must migrate and drain exactly once")
    check(read_lines(legacy_refresh_log) == [
        "--user --no-block restart appstore.timer",
        "--user --no-block stop appstore.timer",
    ], "legacy recovery must end with one stop: {}".format(
        read_lines(legacy_refresh_log)))

    # Lock busy and I/O error must never stop the timer.
    reset_server(fixture, 200)
    busy = fixture.case("timer-busy")
    busy_log = busy.directory / "systemctl.log"
    busy_fake = write_fake_systemctl(busy.directory / "fake-systemctl", busy_log)
    busy_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(busy_fake)}
    lock_fd = os.open(str(busy.state / "install-reports.lock"),
                      os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    try:
        result = busy.run(["--install-report-tick"], extra_env=busy_env)
        check(result.rc == 0, "busy tick failed: " + result.output)
        check(read_lines(busy_log) == [],
              "lock-busy tick must not stop timer")
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)
    io_case = fixture.case("timer-io-error")
    io_log = io_case.directory / "systemctl.log"
    io_fake = write_fake_systemctl(io_case.directory / "fake-systemctl", io_log)
    io_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(io_fake)}
    # install-reports.d is a regular file -> directory I/O error.
    (io_case.state / "install-reports.d").write_text("not a directory", encoding="utf-8")
    result = io_case.run(["--install-report-tick"], extra_env=io_env)
    check(result.rc == 0, "io-error tick failed: " + result.output)
    check(read_lines(io_log) == [],
          "I/O error tick must not stop timer")

    # Stop race: an event published while stop is executing is rechecked and
    # restarts the timer.
    race = fixture.case("timer-race")
    reset_server(fixture, 200)
    race_log = race.directory / "systemctl.log"
    race_qdir = race.queue_dir()
    race_entry = queue_entry("race-id", "race-pkg", endpoint)
    race_json = json.dumps(envelope(race_entry), indent=2) + "\n"
    stop_extra = (
        "if [ \"$3\" = \"stop\" ]; then\n"
        "  mkdir -p '" + str(race_qdir) + "'\n"
        "  cat > '" + str(race_qdir / "race-id.json") + "' <<'EOF'\n" +
        race_json +
        "EOF\n"
        "  chmod 600 '" + str(race_qdir / "race-id.json") + "'\n"
        "fi\n"
    )
    race_fake = write_fake_systemctl(race.directory / "fake-systemctl", race_log,
                                     stop_extra)
    result = race.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(race_fake)})
    check(result.rc == 0, "race tick failed: " + result.output)
    calls = read_lines(race_log)
    check(calls == ["--user --no-block stop appstore.timer",
                    "--user --no-block start appstore.timer"],
          "post-stop recheck must start timer for new record, got {}".format(calls))
    check(len(race.record_paths()) == 1,
          "event added during stop must be preserved for next tick")

    log_scenario("timer_core", requests=fixture.server.request_count())


def timer_batch_case(fixture):
    # One tick covers more than 4 records and beyond the old 6-second batch
    # budget, confirming each POST locally immediately before the next one.
    case = fixture.case("timer-batch")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    timer_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake),
                 "M5APPSTORE_INSTALL_REPORT_TIMEOUT": "3"}
    packages = ["batch-pkg-{}".format(index) for index in range(6)]
    case.seed_records([
        queue_entry("batch-{}-id".format(index), package, endpoint)
        for index, package in enumerate(packages)
    ])
    fixture.server.delay = 1.05
    started = time.monotonic()
    process = case.start(["--install-report-tick"], extra_env=timer_env)
    try:
        wait_for_request(fixture.server, package=packages[0], count=1, timeout=6)
        # Wait until first response was received by client and second request is
        # in-flight; the first record must already be gone from disk.
        def first_removed_while_more_pending():
            paths = case.record_paths()
            entries = case.queue_entries()
            done1 = len(paths) == 5 and all(
                e["package"] != packages[0] for e in entries)
            return done1 and fixture.server.request_count() >= 2 and \
                fixture.server.request_count() < len(packages)
        wait_until(first_removed_while_more_pending, timeout=4.0,
                   message="first delivered record was not removed immediately: files={}".format(
                       [p.name for p in case.record_paths()]))
        stdout, stderr = process.communicate(timeout=15)
        elapsed = time.monotonic() - started
        combined = (stdout + stderr).decode("utf-8", errors="replace")
        ALL_OUTPUT_BYTES.append(combined.encode("utf-8", "replace"))
        check(process.returncode == 0, "batch tick failed: " + combined)
    except Exception:
        if process.poll() is None:
            process.kill()
        raise
    check(elapsed > 6.0,
          "one tick must exceed old 6s batch budget when needed, took {:.2f}s".format(
              elapsed))
    check(fixture.server.request_count() == len(packages),
          "one tick must send all >4 records, got {}".format(
              fixture.server.request_count()))
    seen = set()
    for record in fixture.server.snapshot_requests():
        parsed = json.loads(record["body"].decode())
        package = parsed["package"]
        validate_request(record, HASH_A, package)
        seen.add(package)
    check(seen == set(packages), "batch tick delivered wrong packages")
    check(case.record_paths() == [], "batch tick must remove all delivered records")
    check(read_lines(log_path) == ["--user --no-block stop appstore.timer"],
          "batch tick must stop timer once after draining, got {}".format(
              read_lines(log_path)))

    # Concurrent new install during a running tick is picked up by the same
    # tick's fast rescan and delivered exactly once (without waiting for the
    # next 30s timer cycle); the first pass ends with all records drained and a
    # single timer stop.
    concurrent = fixture.case("timer-concurrent")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    conc_log = concurrent.directory / "systemctl.log"
    conc_fake = write_fake_systemctl(concurrent.directory / "fake-systemctl", conc_log)
    conc_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(conc_fake),
                "M5APPSTORE_INSTALL_REPORT_TIMEOUT": "3"}
    seed_pkgs = ["concat-pkg-{}".format(i) for i in range(3)]
    concurrent.seed_records([
        queue_entry("concat-{}-id".format(i), package, endpoint)
        for i, package in enumerate(seed_pkgs)
    ])
    fixture.server.delay = 0.5
    conc_started = time.monotonic()
    process = concurrent.start(["--install-report-tick"], extra_env=conc_env)
    try:
        wait_for_request(fixture.server, package=seed_pkgs[0], count=1, timeout=6)
        concurrent.set_dpkg({"new-pkg": "1.0.0"})
        result = concurrent.finalize(
            "tx-concurrent", action="install", package="new-pkg", expected="1.0.0",
            app_snapshot=concurrent.app_snapshot(package="new-pkg", version="1.0.0"),
            extra_env=conc_env)
        check(result.rc == 0, "concurrent finalize failed: " + result.output)
        stdout, stderr = process.communicate(timeout=15)
        combined = (stdout + stderr).decode("utf-8", errors="replace")
        ALL_OUTPUT_BYTES.append(combined.encode("utf-8", "replace"))
        check(process.returncode == 0, "concurrent tick failed: " + combined)
    except Exception:
        if process.poll() is None:
            process.kill()
        raise
    conc_elapsed = time.monotonic() - conc_started
    check(conc_elapsed < 8.0,
          "same tick must rescan and deliver the appended record quickly, took {:.2f}s".format(
              conc_elapsed))
    for package in seed_pkgs + ["new-pkg"]:
        check(fixture.server.request_count(package) == 1,
              "same tick must deliver {} exactly once, got {}".format(
                  package, fixture.server.request_count(package)))
    check(concurrent.record_paths() == [],
          "same tick must drain appended record: {}".format(
              [entry for entry in concurrent.queue_entries()]))
    calls = read_lines(conc_log)
    check("--user --no-block restart appstore.timer" in calls,
          "concurrent finalize must notify timer restart: {}".format(calls))
    check(calls.count("--user --no-block restart appstore.timer") == 1,
          "concurrent finalize must notify restart once: {}".format(calls))
    check(calls.count("--user --no-block stop appstore.timer") == 1,
          "tick must self-stop once after all records succeed: {}".format(calls))
    check(calls[-1] == "--user --no-block stop appstore.timer",
          "tick stop must follow all deliveries: {}".format(calls))
    log_scenario("timer_batch", elapsed=round(elapsed, 2),
                 requests=fixture.server.request_count())


def writeback_fault_case(fixture):
    # CLI fallback writeback lock fault: server responds 200 while a lock holder
    # briefly holds install-reports.lock; outcome retry writes back locally
    # without resending HTTP.
    case = fixture.case("writeback-lock")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    package = "writeback-lock-pkg"
    case.seed_records([queue_entry("wb-lock-entry", package, endpoint)])
    fault = QueueLockFault(case.state / "install-reports.lock")

    def before_response(record):
        fault.acquire()
        fault.schedule_release(0.35)

    fixture.server.before_response = before_response
    result = case.run(["--summary"], timeout=10)
    check(result.rc == 0, "writeback lock summary failed: " + result.output)
    check(fixture.server.request_count(package) == 1,
          "writeback lock retry must not resend HTTP request")
    check(case.record_paths() == [],
          "writeback lock retry must confirm 2xx locally after lock release")
    check(result.elapsed >= 0.3,
          "writeback lock test did not exercise retry window")
    fixture.server.before_response = None

    # Readonly queue directory fault during response: local writeback retries
    # without re-POST and deletes only after permissions are restored.
    if readonly_directory_fault_enforceable(case.queue_dir()):
        case2 = fixture.case("writeback-readonly")
        reset_server(fixture, 200)
        endpoint2 = fixture.server.url()
        package2 = "writeback-ro-pkg"
        case2.seed_records([queue_entry("wb-ro-entry", package2, endpoint2)])
        fault_ro = ReadOnlyDirFault(case2.queue_dir())

        def before_response_ro(record):
            fault_ro.make_readonly()
            fault_ro.schedule_restore(0.35)

        fixture.server.before_response = before_response_ro
        result = case2.run(["--summary"], timeout=10)
        check(result.rc == 0, "writeback readonly summary failed: " + result.output)
        check(fixture.server.request_count(package2) == 1,
              "writeback readonly retry must not resend HTTP request")
        check(case2.record_paths() == [],
              "writeback readonly retry must confirm 2xx locally after restore")
        check(result.elapsed >= 0.3,
              "writeback readonly test did not exercise retry window")
        fixture.server.before_response = None
    else:
        print("SCENARIO writeback_readonly_skipped permission not enforceable")

    # Tick local write-back retry: 200 while the queue lock is held briefly is
    # applied locally once within the bounded tick write-back window without a
    # second HTTP request, then the timer stops normally.
    tick_ok = fixture.case("writeback-tick-lock-release")
    reset_server(fixture, 200)
    tick_endpoint = fixture.server.url()
    tick_pkg = "writeback-tick-ok-pkg"
    tick_ok.seed_records([queue_entry("wb-tick-ok-entry", tick_pkg, tick_endpoint)])
    tick_fault = QueueLockFault(tick_ok.state / "install-reports.lock")
    tick_guard = threading.Lock()

    def tick_release_hook(record):
        with tick_guard:
            tick_fault.acquire()
        tick_fault.schedule_release(0.4)

    fixture.server.before_response = tick_release_hook
    tick_log = tick_ok.directory / "systemctl.log"
    tick_fake = write_fake_systemctl(
        tick_ok.directory / "fake-systemctl", tick_log)
    try:
        result = tick_ok.run(["--install-report-tick"], extra_env={
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(tick_fake)},
            timeout=10)
        check(result.rc == 0, "tick writeback release failed: " + result.output)
        check(fixture.server.request_count(tick_pkg) == 1,
              "tick writeback retry must not resend HTTP request")
        check(tick_ok.record_paths() == [],
              "tick writeback retry must delete confirmed record after lock release")
        check(result.elapsed >= 0.3 and result.elapsed < 4.0,
              "tick writeback retry must stay bounded, took {:.2f}s".format(
                  result.elapsed))
        check(read_lines(tick_log) == ["--user --no-block stop appstore.timer"],
              "successful tick writeback retry must stop timer once: {}".format(
                  read_lines(tick_log)))
    finally:
        tick_fault.cleanup()
        fixture.server.before_response = None

    # Tick 200 with the queue mutation lock held beyond the bounded local
    # write-back window: same tick must not resend the confirmed id, preserve
    # the record and keep the timer active; a later tick delivers it once.
    tick_timeout = fixture.case("writeback-tick-lock-timeout")
    reset_server(fixture, 200)
    timeout_pkg = "writeback-tick-timeout-pkg"
    tick_timeout.seed_records([
        queue_entry("wb-tick-timeout-entry", timeout_pkg, fixture.server.url())
    ])
    timeout_fault = QueueLockFault(tick_timeout.state / "install-reports.lock")
    timeout_guard = threading.Lock()

    def tick_timeout_hook(record):
        with timeout_guard:
            timeout_fault.acquire()

    fixture.server.before_response = tick_timeout_hook
    timeout_log = tick_timeout.directory / "systemctl.log"
    timeout_fake = write_fake_systemctl(
        tick_timeout.directory / "fake-systemctl", timeout_log)
    try:
        result = tick_timeout.run(["--install-report-tick"], extra_env={
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(timeout_fake)},
            timeout=10)
        check(result.rc == 0, "tick writeback timeout failed: " + result.output)
        check(fixture.server.request_count(timeout_pkg) == 1,
              "same tick must not resend 200 after local writeback timeout, got {}".format(
                  fixture.server.request_count(timeout_pkg)))
        check(len(tick_timeout.record_paths()) == 1,
              "record must stay queued when local writeback times out")
        check(result.elapsed >= 1.8 and result.elapsed < 4.5,
              "tick writeback retry window must be bounded ~2s, took {:.2f}s".format(
                  result.elapsed))
        check(read_lines(timeout_log) == [],
              "writeback timeout must not stop timer: {}".format(
                  read_lines(timeout_log)))
        check(lock_file_available(
            tick_timeout.state / "install-reports.flush.lock"),
            "flush lock must be released after writeback timeout")
        timeout_fault.cleanup()
        fixture.server.before_response = None
        result = tick_timeout.run(["--install-report-tick"], extra_env={
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(timeout_fake)},
            timeout=10)
        check(result.rc == 0, "tick writeback recovery failed: " + result.output)
        check(fixture.server.request_count(timeout_pkg) == 2,
              "recovery tick should deliver the preserved record once")
        check(tick_timeout.record_paths() == [],
              "recovery tick must drain record")
        check(read_lines(timeout_log) == ["--user --no-block stop appstore.timer"],
              "recovery tick must stop timer once: {}".format(
                  read_lines(timeout_log)))
    finally:
        timeout_fault.cleanup()
        fixture.server.before_response = None

    # Tick 422 with the same long lock fault: the confirmed permanent result
    # is not resent within the tick; the record stays in the main queue and the
    # timer stays active until local quarantine writeback can succeed.
    tick_perm = fixture.case("writeback-tick-422-timeout")
    reset_server(fixture, 422)
    perm_pkg = "writeback-tick-422-pkg"
    tick_perm.seed_records([
        queue_entry("wb-tick-422-entry", perm_pkg, fixture.server.url())
    ])
    perm_fault = QueueLockFault(tick_perm.state / "install-reports.lock")
    perm_guard = threading.Lock()

    def tick_perm_hook(record):
        with perm_guard:
            perm_fault.acquire()

    fixture.server.before_response = tick_perm_hook
    perm_log = tick_perm.directory / "systemctl.log"
    perm_fake = write_fake_systemctl(
        tick_perm.directory / "fake-systemctl", perm_log)
    try:
        result = tick_perm.run(["--install-report-tick"], extra_env={
            "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(perm_fake)},
            timeout=10)
        check(result.rc == 0, "tick 422 writeback timeout failed: " + result.output)
        check(fixture.server.request_count(perm_pkg) == 1,
              "same tick must not resend 422 after local writeback timeout, got {}".format(
                  fixture.server.request_count(perm_pkg)))
        check(len(tick_perm.record_paths()) == 1 and
              tick_perm.rejected_paths() == [],
              "422 record must stay in main queue when quarantine is locked")
        check(result.elapsed >= 1.8 and result.elapsed < 4.5,
              "tick 422 writeback window must stay bounded, took {:.2f}s".format(
                  result.elapsed))
        check(read_lines(perm_log) == [],
              "422 quarantine lock timeout must not stop timer")
    finally:
        perm_fault.cleanup()
        fixture.server.before_response = None

    # Tick 200 with queue directory temporarily unwritable: local writeback
    # retries only after permissions recover, one request total, then stop.
    if readonly_directory_fault_enforceable(case.queue_dir()):
        tick_ro = fixture.case("writeback-tick-readonly-release")
        reset_server(fixture, 200)
        ro_pkg = "writeback-tick-ro-pkg"
        tick_ro.seed_records([
            queue_entry("wb-tick-ro-entry", ro_pkg, fixture.server.url())
        ])
        ro_fault = ReadOnlyDirFault(tick_ro.queue_dir())
        ro_guard = threading.Lock()

        def tick_ro_hook(record):
            with ro_guard:
                ro_fault.make_readonly()
            ro_fault.schedule_restore(0.4)

        fixture.server.before_response = tick_ro_hook
        ro_log = tick_ro.directory / "systemctl.log"
        ro_fake = write_fake_systemctl(
            tick_ro.directory / "fake-systemctl", ro_log)
        try:
            result = tick_ro.run(["--install-report-tick"], extra_env={
                "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(ro_fake)},
                timeout=10)
            check(result.rc == 0, "tick readonly writeback failed: " + result.output)
            check(fixture.server.request_count(ro_pkg) == 1,
                  "tick readonly writeback must not resend HTTP request")
            check(tick_ro.record_paths() == [],
                  "tick readonly writeback must confirm after restore")
            check(read_lines(ro_log) == ["--user --no-block stop appstore.timer"],
                  "tick readonly writeback recovery must stop timer once: {}".format(
                      read_lines(ro_log)))
        finally:
            ro_fault.cleanup()
            fixture.server.before_response = None
    else:
        print("SCENARIO writeback_tick_readonly_skipped permission not enforceable uid={}".format(
            os.geteuid()))
        log_scenario("writeback_tick_readonly_skipped",
                     reason="readonly_permission_fault_not_enforceable",
                     uid=os.geteuid())

    log_scenario("writeback_fault", requests=fixture.server.request_count())


def cleanup_fault(fault):
    if fault is None:
        return
    if hasattr(fault, "cleanup"):
        fault.cleanup()
    elif hasattr(fault, "release"):
        fault.release()
    else:
        fault.restore()


def cli_lock_and_snapshot_cases(fixture):
    # Busy queue snapshot lock: CLI flush returns promptly, preserves the
    # record and releases the flush lock; after release it delivers once.
    busy = fixture.case("cli-snapshot-lock-busy")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    busy_pkg = "cli-snapshot-busy-pkg"
    busy.seed_records([
        queue_entry("cli-snapshot-busy-entry", busy_pkg, endpoint)
    ])
    busy_record = busy.record_paths()[0]
    busy_before = busy_record.read_bytes()
    busy_fault = QueueLockFault(busy.state / "install-reports.lock")
    busy_fault.acquire()
    try:
        result = busy.run(["--summary"], timeout=8)
        check(result.rc == 0,
              "summary with busy snapshot lock failed: " + result.output)
        check(fixture.server.request_count(busy_pkg) == 0,
              "summary must yield while snapshot queue lock is busy")
        check(result.elapsed < 3.0,
              "summary waited {:.3f}s on a busy snapshot lock".format(
                  result.elapsed))
        check(busy_record.read_bytes() == busy_before,
              "queue must be preserved while snapshot lock is busy")
        check(lock_file_available(busy.state / "install-reports.flush.lock"),
              "flush lock must be released when snapshot lock is busy")
    finally:
        busy_fault.cleanup()
    recovery = busy.run(["--summary"], timeout=10)
    check(recovery.rc == 0,
          "summary after snapshot lock release failed: " + recovery.output)
    check(fixture.server.request_count(busy_pkg) == 1,
          "queued record must send once after snapshot lock release")
    validate_request(fixture.server.requests[-1], HASH_A, busy_pkg)
    check(busy.record_paths() == [],
          "queue must clear after snapshot lock release delivery")
    check(lock_file_available(busy.state / "install-reports.lock") and
          lock_file_available(busy.state / "install-reports.flush.lock"),
          "locks must be available after snapshot lock recovery")
    log_scenario("cli_snapshot_lock_busy", requests=fixture.server.request_count())

    # Write-back lock released within the CLI flush budget: local writeback
    # retries without re-POST, then deletes once; follow-up does not resend.
    release = fixture.case("cli-writeback-lock-release")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    release_pkg = "cli-writeback-release-pkg"
    release.seed_records([
        queue_entry("cli-writeback-release-entry", release_pkg, endpoint)
    ])
    release_fault = QueueLockFault(release.state / "install-reports.lock")
    release_guard = threading.Lock()

    def release_hook(record):
        with release_guard:
            release_fault.acquire()
        release_fault.schedule_release(0.8)

    fixture.server.before_response = release_hook
    try:
        result = release.run(["--summary"], timeout=10)
        check(result.rc == 0,
              "summary with briefly held writeback lock failed: " + result.output)
        check(fixture.server.request_count(release_pkg) == 1,
              "brief writeback contention must not resend the request")
        check(release.record_paths() == [],
              "writeback should complete after lock release: {}".format(
                  release.queue_entries()))
        check(0.5 <= result.elapsed < 5.0,
              "bounded writeback retry elapsed {:.3f}s".format(result.elapsed))
        check(lock_file_available(release.state / "install-reports.flush.lock"),
              "flush lock must be released after bounded writeback")
    finally:
        release_fault.cleanup()
        fixture.server.before_response = None
    followup = release.run(["--summary"], timeout=10)
    check(followup.rc == 0, "writeback release followup failed: " + followup.output)
    check(fixture.server.request_count(release_pkg) == 1,
          "followup summary must not resend already delivered record")
    check(release.record_paths() == [], "queue must stay empty after followup")
    check(lock_file_available(release.state / "install-reports.lock") and
          lock_file_available(release.state / "install-reports.flush.lock"),
          "locks must be available after writeback release followup")
    log_scenario("cli_writeback_lock_release",
                 elapsed=round(result.elapsed, 3),
                 requests=fixture.server.request_count())

    # Write-back lock held past the bounded CLI budget (~6s): flush gives up
    # in bounded time, releases the flush lock, preserves the record unchanged
    # and never re-sends in the same process; recovery delivers once.
    timeout = fixture.case("cli-writeback-lock-timeout")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    timeout_pkg = "cli-writeback-timeout-pkg"
    timeout.seed_records([
        queue_entry("cli-writeback-timeout-entry", timeout_pkg, endpoint)
    ])
    timeout_record = timeout.record_paths()[0]
    timeout_before = timeout_record.read_bytes()
    timeout_fault = QueueLockFault(timeout.state / "install-reports.lock")
    timeout_guard = threading.Lock()

    def timeout_hook(record):
        with timeout_guard:
            timeout_fault.acquire()

    fixture.server.before_response = timeout_hook
    try:
        result = timeout.run(["--summary"], timeout=10)
        check(result.rc == 0,
              "summary with long writeback lock failed: " + result.output)
        check(fixture.server.request_count(timeout_pkg) == 1,
              "held writeback lock must not resend the request")
        check(timeout_record.read_bytes() == timeout_before,
              "timed-out writeback must preserve the original record bytes")
        check(4.5 <= result.elapsed < 8.5,
              "summary must give up after bounded ~6s writeback budget, took {:.3f}s".format(
                  result.elapsed))
        check(lock_file_available(timeout.state / "install-reports.flush.lock"),
              "flush lock must be released when writeback times out")
        check(not lock_file_available(timeout.state / "install-reports.lock"),
              "test fault should still hold the queue lock before recovery")
    finally:
        timeout_fault.cleanup()
        fixture.server.before_response = None
    recovery = timeout.run(["--summary"], timeout=10)
    check(recovery.rc == 0,
          "recovery summary after writeback lock release failed: " + recovery.output)
    check(fixture.server.request_count(timeout_pkg) == 2,
          "recovery summary should deliver preserved record once")
    validate_request(fixture.server.requests[-1], HASH_A, timeout_pkg)
    check(timeout.record_paths() == [],
          "queue should clear after recovery delivery")
    check(lock_file_available(timeout.state / "install-reports.lock") and
          lock_file_available(timeout.state / "install-reports.flush.lock"),
          "locks must be available after recovery summary")
    log_scenario("cli_writeback_lock_timeout",
                 elapsed=round(result.elapsed, 3),
                 requests=fixture.server.request_count())


def same_name_replacement_case(fixture):
    # Same-filename replacement during an in-flight POST: the outcome of the
    # old snapshot must not delete/overwrite the replacement, and the same id
    # must not be resent within the same tick; the next tick delivers the
    # replacement record once.
    case = fixture.case("replace-tick")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    old_pkg = "replace-tick-old-pkg"
    new_pkg = "replace-tick-new-pkg"
    replace_uuid = app_uuid_for("replace-shared-app")
    record_path = case.queue_dir() / (replace_uuid + ".json")
    write_record_atomic(
        record_path, queue_entry(replace_uuid, old_pkg, endpoint,
                                 app_uuid=replace_uuid))
    replacement = queue_entry(replace_uuid, new_pkg, endpoint,
                              app_uuid=replace_uuid)
    guard = threading.Lock()
    replaced = {"done": False}

    def hook(record):
        with guard:
            if replaced["done"]:
                return
            replaced["done"] = True
        write_record_atomic(record_path, replacement)

    fixture.server.before_response = hook
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    timer_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}
    try:
        result = case.run(["--install-report-tick"], extra_env=timer_env, timeout=10)
        check(result.rc == 0, "replacement tick failed: " + result.output)
        check(fixture.server.request_count(old_pkg) == 1,
              "old snapshot must be attempted once")
        check(fixture.server.request_count(new_pkg) == 0,
              "same id replacement must not be resent within the same tick")
        check(len(case.record_paths()) == 1 and
              case.record_paths()[0].name == replace_uuid + ".json" and
              read_record(case.record_paths()[0]) == replacement,
              "replacement record must be preserved untouched: {}".format(
                  case.queue_entries()))
        check(read_lines(log_path) == [],
              "replacement pending work must keep timer active: {}".format(
                  read_lines(log_path)))
    finally:
        fixture.server.before_response = None
    result = case.run(["--install-report-tick"], extra_env=timer_env, timeout=10)
    check(result.rc == 0, "replacement follow-up tick failed: " + result.output)
    check(fixture.server.request_count(old_pkg) == 1 and
          fixture.server.request_count(new_pkg) == 1,
          "follow-up tick must deliver only the replacement record once")
    validate_request(fixture.server.requests[-1], HASH_A, new_pkg, replace_uuid)
    check(case.record_paths() == [], "replacement follow-up tick must drain queue")
    check(read_lines(log_path) == ["--user --no-block stop appstore.timer"],
          "replacement follow-up tick must stop timer once: {}".format(
              read_lines(log_path)))
    log_scenario("same_name_replacement", requests=fixture.server.request_count())


def duplicate_merge_case(fixture):
    # Duplicate independent files for the same endpoint/device_hash/package/
    # hash_version are merged during the locked scan: a due pair sends one POST
    # total; a pair where one file carries a valid backoff keeps that primary
    # record/id/attempts/deadline and removes the fresh duplicate without
    # sending or resetting the schedule.
    case = fixture.case("duplicate-merge-due")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    package = "duplicate-merge-pkg"
    case.seed_records([
        queue_entry("duplicate-merge-a", package, endpoint),
        queue_entry("duplicate-merge-b", package, endpoint),
    ])
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    result = case.run(["--install-report-tick"], extra_env={
        "M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}, timeout=10)
    check(result.rc == 0, "duplicate merge tick failed: " + result.output)
    check(fixture.server.request_count(package) == 1,
          "same-key duplicate files must send exactly one POST, got {}".format(
              fixture.server.request_count(package)))
    validate_request(fixture.server.requests[0], HASH_A, package)
    check(case.record_paths() == [], "duplicate merge tick must drain queue")
    check(read_lines(log_path) == ["--user --no-block stop appstore.timer"],
          "duplicate merge tick must stop timer once: {}".format(
              read_lines(log_path)))

    backoff = fixture.case("duplicate-merge-backoff")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    backoff_pkg = "duplicate-merge-backoff-pkg"
    deadline = int(time.time()) + 600
    backoff.seed_records([
        queue_entry("duplicate-backoff-main", backoff_pkg, endpoint,
                    attempts=2, next_attempt_at=deadline),
        queue_entry("duplicate-backoff-fresh", backoff_pkg, endpoint,
                    attempts=0, next_attempt_at=0),
    ])
    result = backoff.run(["--summary"], timeout=10)
    check(result.rc == 0, "duplicate backoff summary failed: " + result.output)
    check(fixture.server.request_count(backoff_pkg) == 0,
          "merged backoff primary must not be sent before its deadline")
    remaining = backoff.queue_entries()
    check(len(remaining) == 1 and
          remaining[0]["id"] == "duplicate-backoff-main" and
          remaining[0]["attempts"] == 2 and
          remaining[0]["next_attempt_at"] == deadline,
          "merge must preserve primary id/attempts/deadline: {}".format(remaining))
    check(not (backoff.queue_dir() / "duplicate-backoff-fresh.json").exists(),
          "fresh duplicate file must be removed after merge")
    check(fixture.server.unique_keys == set(),
          "backoff duplicate merge must not create a server unique key")
    log_scenario("duplicate_merge", requests=fixture.server.request_count())


def install_first_request_fault(case, fault_kind, hold_seconds):
    if fault_kind == "lock":
        fault = QueueLockFault(case.state / "install-reports.lock")
    else:
        fault = ReadOnlyDirFault(case.queue_dir())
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

    return fault, hook


def ui_fault_terminal_case(fixture, harness, fault_kind, status):
    if not harness:
        return
    name = "ui-fault-{}-{}".format(fault_kind, status)
    case = fixture.case(name)
    reset_server(fixture, status)
    endpoint = fixture.server.url()
    package = "fault-{}-{}-pkg".format(fault_kind, status)
    case.seed_records([queue_entry("fault-{}-{}-entry".format(fault_kind, status),
                                   package, endpoint)])
    if fault_kind == "write" and not readonly_directory_fault_enforceable(
            case.queue_dir()):
        print("SCENARIO {} skipped: read-only queue directory permission fault "
              "not enforceable for uid {}".format(name, os.geteuid()))
        log_scenario(name + "_skipped",
                     reason="readonly_permission_fault_not_enforceable",
                     uid=os.geteuid(), http_status=status)
        return
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    fault, hook = install_first_request_fault(case, fault_kind, 1.0)
    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request", timeout=5)
        check(reply.startswith("OK request"), name + " request failed: " + reply)
        wait_for_request(fixture.server, package=package, count=1, timeout=6)
        wait_until(
            lambda: fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=3.0, message=name + " response was not sent")
        time.sleep(0.45)
        check(fixture.server.request_count(package) == 1,
              "{} must not hot-resend during fault window, got {}".format(
                  name, fixture.server.request_count(package)))
        check(len(case.record_paths()) == 1 and
              case.rejected_paths() == [],
              "{} record must stay unapplied during fault window".format(name))
        wait_until(lambda: case.record_paths() == [], timeout=6.0,
                   message="{} writeback did not recover: {}".format(
                       name, case.queue_entries()))
        wait_for_flush_idle(case, timeout=4.0)
        check(fixture.server.request_count(package) == 1,
              "{} recovery must not resend HTTP request".format(name))
        if status == 422:
            rejected = case.rejected_paths()
            check(len(rejected) == 1 and
                  read_record(rejected[0])["package"] == package,
                  "{} 422 must quarantine exactly once".format(name))
        else:
            check(case.rejected_paths() == [],
                  "{} 2xx must delete without quarantine".format(name))
        reply = driver_command(process, "quit", timeout=5)
        check(reply.startswith("OK quit"), name + " quit failed: " + reply)
        finish_process(process, time.monotonic(), timeout=5.0)
        log_scenario(name, http_status=status, fault=fault_kind,
                     requests=fixture.server.request_count(), queue_after=[])
    finally:
        cleanup_fault(fault)
        fixture.server.before_response = None
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_fault_retry_case(fixture, harness, fault_kind):
    if not harness:
        return
    name = "ui-fault-{}-500".format(fault_kind)
    case = fixture.case(name)
    reset_server(fixture, 500)
    endpoint = fixture.server.url()
    package = "fault-{}-500-pkg".format(fault_kind)
    case.seed_records([queue_entry("fault-{}-500-entry".format(fault_kind),
                                   package, endpoint)])
    if fault_kind == "write" and not readonly_directory_fault_enforceable(
            case.queue_dir()):
        print("SCENARIO {} skipped: read-only queue directory permission fault "
              "not enforceable for uid {}".format(name, os.geteuid()))
        log_scenario(name + "_skipped",
                     reason="readonly_permission_fault_not_enforceable",
                     uid=os.geteuid())
        return
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    hold_seconds = 8.0
    fault, hook = install_first_request_fault(case, fault_kind, hold_seconds)
    fixture.server.before_response = hook
    process = start_harness_process(
        case, harness, ["--ui-test-driver", str(case.state)])
    try:
        reply = driver_command(process, "request", timeout=5)
        check(reply.startswith("OK request"), name + " request failed: " + reply)
        wait_for_request(fixture.server, package=package, count=1, timeout=6)
        wait_until(
            lambda: fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=3.0, message=name + " response was not sent")
        first_record = fixture.server.snapshot_requests()[0]
        time.sleep(0.6)
        check(fixture.server.request_count(package) == 1,
              "{} must not hot-resend during fault window".format(name))
        wait_until(
            lambda: any(entry.get("package") == package and
                        entry.get("attempts") == 1
                        for entry in case.queue_entries()),
            timeout=12.0,
            message="{} writeback did not persist attempts=1: {}".format(
                name, case.queue_entries()))
        check(fixture.server.request_count(package) == 1,
              "{} must not resend after local writeback recovery".format(name))
        entry = case.record_for_package(package)
        check(entry is not None and entry["attempts"] == 1,
              "{} outcome must be applied exactly once: {}".format(name, entry))
        deadline = entry["next_attempt_at"]
        responded_wall = first_record["responded_wall"]
        release_wall = (fault.release_wall if fault_kind == "lock"
                        else fault.restore_wall)
        check(release_wall is not None,
              "{} fault release time missing".format(name))
        check(deadline >= math.ceil(responded_wall) + 30,
              "{} deadline {} earlier than 30s backoff".format(name, deadline))
        check(deadline <= math.ceil(responded_wall) + 37,
              "{} deadline {} beyond 30s+20% jitter from first failure".format(
                  name, deadline))
        check(deadline < math.ceil(release_wall) + 30,
              "{} backoff must be based on first failure time {:.3f}, not "
              "writeback recovery time {:.3f} (deadline {})".format(
                  name, responded_wall, release_wall, deadline))
        # Recovery retry: make the preserved record due, wake the UI worker,
        # and verify it is delivered once and cleaned up.
        fixture.server.status = 200
        fixture.server.before_response = None
        make_queue_due(case, package)
        reply = driver_command(process, "request", timeout=5)
        check(reply.startswith("OK request"), name + " retry wake failed: " + reply)
        wait_until(lambda: fixture.server.request_count(package) == 2,
                   timeout=6.0,
                   message="{} did not retry after backoff/make-due".format(name))
        wait_until(lambda: case.record_paths() == [], timeout=5.0,
                   message="{} retry did not clear queue: {}".format(
                       name, case.queue_entries()))
        wait_for_flush_idle(case, timeout=4.0)
        check(fixture.server.snapshot_requests()[-1]["response_status"] == 200,
              "{} recovery retry response mismatch".format(name))
        validate_request(fixture.server.snapshot_requests()[-1], HASH_A, package)
        reply = driver_command(process, "quit", timeout=5)
        check(reply.startswith("OK quit"), name + " quit failed: " + reply)
        finish_process(process, time.monotonic(), timeout=5.0)
        log_scenario(
            name, fault=fault_kind, backoff_seconds=30,
            fault_hold_ms=int(round(hold_seconds * 1000)),
            deadline=deadline,
            deadline_after_first_failure_s=round(
                deadline - responded_wall, 3),
            failure_to_release_s=round(release_wall - responded_wall, 3),
            requests=fixture.server.request_count(), queue_after=[])
    finally:
        cleanup_fault(fault)
        fixture.server.before_response = None
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_replaced_record_case(fixture, harness):
    if not harness:
        return
    case = fixture.case("ui-replaced-record")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    other_endpoint = "https://replacement.invalid/v1/installations"
    old_pkg = "replace-old-pkg"
    new_pkg = "replace-new-pkg"
    replace_uuid = app_uuid_for("ui-replace-shared-app")
    record_path = case.queue_dir() / (replace_uuid + ".json")
    write_record_atomic(
        record_path, queue_entry(replace_uuid, old_pkg, endpoint,
                                 app_uuid=replace_uuid))
    replacement = queue_entry(replace_uuid, new_pkg, other_endpoint,
                              app_uuid=replace_uuid)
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
        reply = driver_command(process, "request", timeout=5)
        check(reply.startswith("OK request"), "UI replaced request failed: " + reply)
        wait_for_request(fixture.server, package=old_pkg, count=1, timeout=6)
        wait_until(
            lambda: fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=3.0, message="UI replaced response was not sent")
        time.sleep(0.35)
        write_record_atomic(record_path, replacement)
        fault.release()
        time.sleep(0.5)
        wait_for_flush_idle(case, timeout=4.0)
        check(fixture.server.request_count(old_pkg) == 1 and
              fixture.server.request_count(new_pkg) == 0,
              "replaced record must not trigger another request")
        remaining = case.queue_entries()
        check(len(remaining) == 1 and remaining[0]["id"] == replace_uuid and
              remaining[0]["uuid"] == replace_uuid and
              remaining[0]["package"] == new_pkg and
              remaining[0]["endpoint"] == other_endpoint,
              "replaced record must be preserved untouched: {}".format(remaining))
        reply = driver_command(process, "quit", timeout=5)
        check(reply.startswith("OK quit"), "UI replaced quit failed: " + reply)
        finish_process(process, time.monotonic(), timeout=5.0)
        log_scenario("ui_replaced_record",
                     requests=fixture.server.request_count(),
                     queue_after=queue_log(case))
    finally:
        cleanup_fault(fault)
        fixture.server.before_response = None
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_cli_summary_pending_case(fixture, harness, fault_kind):
    if not harness:
        return
    name = "ui-cli-summary-pending-{}".format(fault_kind)
    case = fixture.case("ui-cli-summary-" + fault_kind)
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    package = "cli-summary-{}-pkg".format(fault_kind)
    case.seed_records([
        queue_entry("cli-summary-{}-entry".format(fault_kind), package, endpoint)
    ])
    if fault_kind == "write" and not readonly_directory_fault_enforceable(
            case.queue_dir()):
        print("SCENARIO {} skipped: read-only queue directory permission fault "
              "not enforceable for uid {}".format(name, os.geteuid()))
        log_scenario(name + "_skipped",
                     reason="readonly_permission_fault_not_enforceable",
                     uid=os.geteuid())
        return
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    fault, hook = install_first_request_fault(case, fault_kind, 1.5)
    fixture.server.before_response = hook
    started = time.monotonic()
    process = start_harness_process(
        case, harness, ["--ui-auto-drain", str(case.state)])
    try:
        wait_for_request(fixture.server, package=package, count=1, timeout=6)
        wait_until(
            lambda: fixture.server.snapshot_requests()[0]["responded_at"] is not None,
            timeout=3.0, message=name + " response was not sent")
        time.sleep(0.35)
        before_summary = fixture.server.request_count(package)
        summary = case.run(["--summary"], timeout=10)
        after_summary = fixture.server.request_count(package)
        time.sleep(0.25)
        after_wait = fixture.server.request_count(package)
        result = finish_process(process, started, timeout=15.0)
        check(summary.rc == 0,
              name + " concurrent CLI summary failed: " + summary.output)
        check(result.rc == 0, name + " harness failed: " + result.output)
        check(before_summary == 1 and after_summary == 1 and after_wait == 1,
              "{} concurrent CLI must not steal/send stale record ({}/{}/{})".format(
                  name, before_summary, after_summary, after_wait))
        check(fixture.server.request_count(package) == 1,
              "{} expected one request total, got {}".format(
                  name, fixture.server.request_count(package)))
        validate_request(fixture.server.requests[0], HASH_A, package)
        check(case.record_paths() == [],
              "{} queue must settle after UI writeback recovery".format(name))
        log_scenario(name, summary_rc=summary.rc,
                     requests=fixture.server.request_count(),
                     summary_elapsed=round(summary.elapsed, 3))
    finally:
        cleanup_fault(fault)
        fixture.server.before_response = None
        if process.poll() is None:
            process.kill()
            process.communicate()


def ui_fallback_cases(fixture, harness):
    if not harness:
        print("UI worker harness cases skipped: APPSTORE_UI_TEST_HARNESS not set")
        return
    # UI finalize async fallback + Retry-After auto retry + drain >4 records.
    case = fixture.case("ui-retry")
    reset_server(fixture, 200)
    attempt_lock = threading.Lock()
    attempts = []

    def flaky_status(method, path, body):
        with attempt_lock:
            attempts.append(1)
            return 503 if len(attempts) == 1 else 200

    fixture.server.status = flaky_status
    fixture.server.extra_headers = {"Retry-After": "1"}
    case.env["M5APPSTORE_INSTALL_REPORT_TIMEOUT"] = "2"
    case.set_dpkg({"ui-retry-pkg": "1.0.0"})
    ui_retry_uuid = app_uuid_for_package("ui-retry-pkg")
    retry_observation = {}

    def observe_retry_record(record):
        if record.get("response_status") != 200 or retry_observation:
            return
        paths = case.record_paths()
        if len(paths) == 1:
            retry_observation["path"] = paths[0]
            retry_observation["entry"] = read_record(paths[0])

    fixture.server.before_response = observe_retry_record
    case.write_pending("tx-ui-retry", action="install", app_id=ui_retry_uuid,
                       package="ui-retry-pkg", expected="1.0.0",
                       app_snapshot=case.app_snapshot(package="ui-retry-pkg",
                                                      version="1.0.0"))
    result = case.run_binary(
        harness,
        ["--ui-retry-finalize", "--finalize-package", "install", ui_retry_uuid,
         "tx-ui-retry"], timeout=20)
    check(result.rc == 0, "UI auto-retry harness failed: " + result.output)
    check(fixture.server.request_count("ui-retry-pkg") == 2,
          "UI worker must retry once after backoff without refresh, got {}".format(
              fixture.server.request_count("ui-retry-pkg")))
    sent_interval = (fixture.server.requests[-1]["received_at"] -
                     fixture.server.requests[0]["received_at"])
    check(sent_interval >= 1.0,
          "UI worker retried after {:.3f}s before 1s backoff".format(sent_interval))
    check(retry_observation.get("path") is not None and
          retry_observation["path"].name == ui_retry_uuid + ".json" and
          retry_observation["entry"].get("uuid") == ui_retry_uuid and
          retry_observation["entry"].get("id") == ui_retry_uuid and
          retry_observation["entry"].get("attempts") == 1,
          "503 retry must keep the same <uuid>.json record/backoff: {}".format(
              retry_observation))
    validate_request(fixture.server.requests[-1], HASH_A, "ui-retry-pkg",
                     ui_retry_uuid)
    check(case.record_paths() == [], "UI worker must clear record after success")

    # UI drain >4 queued records without refresh.
    drain = fixture.case("ui-drain")
    reset_server(fixture, 200)
    endpoint = fixture.server.url()
    packages = ["ui-drain-pkg-{}".format(index) for index in range(5)]
    drain.seed_records([
        queue_entry("ui-drain-{}".format(index), package, endpoint)
        for index, package in enumerate(packages)
    ])
    result = drain.run_binary(
        harness, ["--ui-auto-drain", str(drain.state)], timeout=20)
    check(result.rc == 0, "UI auto-drain harness failed: " + result.output)
    check(fixture.server.request_count() == 5,
          "UI worker must drain >4 records, got {}".format(
              fixture.server.request_count()))
    check(drain.record_paths() == [], "UI worker must clear all records")
    seen = set()
    for record in fixture.server.snapshot_requests():
        package = json.loads(record["body"].decode())["package"]
        validate_request(record, HASH_A, package)
        seen.add(package)
    check(seen == set(packages), "UI auto drain delivered wrong packages")

    # UI exit while slow request in flight preserves record; restart drains it.
    exit_case = fixture.case("ui-exit-restart")
    reset_server(fixture, 200)
    fixture.server.delay = 4.0
    endpoint = fixture.server.url()
    exit_case.set_dpkg({"ui-exit-pkg": "1.0.0"})
    ui_exit_uuid = app_uuid_for_package("ui-exit-pkg")
    exit_case.write_pending("tx-ui-exit", action="install", app_id=ui_exit_uuid,
                            package="ui-exit-pkg", expected="1.0.0",
                            app_snapshot=exit_case.app_snapshot(
                                package="ui-exit-pkg", version="1.0.0"))
    process = start_harness_process(exit_case, harness,
                                    ["--ui-test-driver", str(exit_case.state)])
    started = time.monotonic()
    try:
        reply = driver_command(
            process, "finalize install {} tx-ui-exit".format(ui_exit_uuid),
            timeout=5)
        check("rc=0" in reply and "result=1" in reply,
              "UI driver finalize failed: " + reply)
        wait_for_request(fixture.server, package="ui-exit-pkg", count=1, timeout=6)
        check(len(exit_case.record_paths()) == 1,
              "record must exist while request is in flight")
        reply = driver_command(process, "quit", timeout=5)
        check("OK quit" in reply, "UI driver quit failed: " + reply)
        finish_process(process, started, timeout=10)
    except Exception:
        if process.poll() is None:
            process.kill()
        raise
    entry = read_record(exit_case.record_paths()[0])
    check(entry["package"] == "ui-exit-pkg" and entry["attempts"] == 0,
          "UI exit before response must preserve record untouched")
    check(exit_case.record_paths()[0].name == ui_exit_uuid + ".json" and
          entry["id"] == ui_exit_uuid and entry["uuid"] == ui_exit_uuid,
          "UI exit record must keep the application uuid filename/content")
    fixture.server.delay = 0.0
    fixture.server.reset_requests()
    result = exit_case.run_binary(
        harness, ["--ui-auto-drain", str(exit_case.state)], timeout=20)
    check(result.rc == 0, "UI restart drain failed: " + result.output)
    check(fixture.server.request_count("ui-exit-pkg") == 1,
          "UI restart must deliver preserved record once")
    validate_request(fixture.server.requests[0], HASH_A, "ui-exit-pkg",
                     ui_exit_uuid)
    check(exit_case.record_paths() == [],
          "UI restart must clear delivered record")
    log_scenario("ui_fallback", requests=fixture.server.request_count())


def legacy_local_hash_case(fixture):
    case = fixture.case("legacy-local-hash")
    package = "legacy-local-pkg"
    endpoint = fixture.server.url()
    reset_server(fixture, 200)
    case.seed_legacy_queue([{
        "id": "legacy-local-entry",
        "device_hash": OLD_HASH_A,
        "package": package,
        "endpoint": endpoint,
        "attempts": 0,
        "next_attempt_at": 0,
    }])
    result = case.run(["--summary"], timeout=10)
    check(result.rc == 0, "legacy local summary failed: " + result.output)
    check(fixture.server.request_count(package) == 1,
          "legacy test entry should deliver to explicit test endpoint once")
    record = fixture.server.requests[0]
    validate_request(record, OLD_HASH_A, package)
    body = json.loads(record["body"].decode("utf-8"))
    check(body["device_hash"] == OLD_HASH_A and body["device_hash"] != HASH_A,
          "legacy stored hash must not be re-hashed or rewritten")
    check(case.record_paths() == [], "legacy local queue should clear after delivery")
    log_scenario("legacy_local_hash", requests=fixture.server.request_count())


BOARD_SERIAL_PLACEHOLDERS = {
    "deadbeefdeadbeef",
    "0123456789abcdef",
    "1234567890abcdef",
    "deadbeefcafebabe",
    "cafebabedeadbeef",
    "00000000ffffffff",
    "ffffffff00000000",
    "1234567812345678",
}
BOARD_WHITESPACE = b" \t\n\v\f\r"
BOARD_RESPONSE_BODY = (
    b'{"status":"ok","sentinel":"board-default-serial-response-body"}'
)


def normalize_local_serial(raw):
    """Mirror appstore_install_report.cpp parse_serial_text byte-for-byte."""
    if isinstance(raw, str):
        raw = raw.encode("utf-8")
    if not isinstance(raw, (bytes, bytearray)):
        return None
    raw = bytes(raw)
    begin = 0
    end = len(raw)
    while end > begin and (raw[end - 1] == 0 or raw[end - 1] in BOARD_WHITESPACE):
        end -= 1
    while begin < end and raw[begin] in BOARD_WHITESPACE:
        begin += 1
    if end - begin != 16:
        return None
    try:
        text = raw[begin:end].decode("ascii").lower()
    except UnicodeDecodeError:
        return None
    if any(ch not in "0123456789abcdef" for ch in text):
        return None
    if all(ch == "0" for ch in text):
        return None
    if all(ch == text[0] for ch in text):
        return None
    if text in BOARD_SERIAL_PLACEHOLDERS:
        return None
    return text


def board_serial_hash(normalized_serial):
    return hashlib.sha256(
        (SERIAL_HASH_PREFIX + normalized_serial).encode("utf-8")
    ).hexdigest()


def read_local_board_serial(proc_device_tree=None, proc_cpuinfo=None):
    device_tree_path = (
        Path("/proc/device-tree/serial-number")
        if proc_device_tree is None
        else Path(proc_device_tree)
    )
    cpuinfo_path = (
        Path("/proc/cpuinfo") if proc_cpuinfo is None else Path(proc_cpuinfo)
    )
    try:
        raw = device_tree_path.read_bytes()
    except OSError:
        raw = None
    if raw is not None:
        normalized = normalize_local_serial(raw)
        if normalized is not None:
            return normalized
    try:
        cpuinfo = cpuinfo_path.read_bytes().decode("latin-1")
    except OSError:
        return None
    for line in cpuinfo.split("\n"):
        if ":" not in line:
            continue
        key, value = line.split(":", 1)
        if key.strip(" \t\r\n\v\f") != "Serial":
            continue
        return normalize_local_serial(value)
    return None


def _assert_board_identifier_free(data, local_serial, expected_hash,
                                  response_body, where):
    lowered = data.lower()
    check(local_serial.encode("ascii") not in lowered,
          "board raw serial leaked into " + where)
    check(expected_hash.encode("ascii") not in lowered,
          "board device hash leaked into " + where)
    check(response_body not in data,
          "board response body leaked into " + where)


def _board_serial_closed_loop(fixture, case, local_serial, package, version,
                              extra_env, log_path):
    """Run the finalize -> timer -> tick closed loop without printing secrets."""
    expected_hash = board_serial_hash(local_serial)
    expected_uuid = app_uuid_for_package(package)
    reset_server(fixture, 200)
    fixture.server.response_body = BOARD_RESPONSE_BODY

    case.set_dpkg({package: version})
    check(not case.queue_dir().exists(),
          "board default-serial queue directory must not pre-exist")
    result = case.finalize(
        "tx-board-default", action="install", package=package, expected=version,
        app_snapshot=case.app_snapshot(package=package, version=version),
        extra_env=extra_env,
    )
    check(result.rc == 0, "board default-serial finalize failed")
    check(not case.pending_path().exists(),
          "board default-serial finalize must clear pending")
    check("PACKAGE_RESULT\tinstall\t{}\t{}\t{}".format(expected_uuid, package, version)
          in result.output,
          "board default-serial finalize result missing")

    paths = case.record_paths()
    check(len(paths) == 1,
          "board default-serial finalize must enqueue one independent record")
    record_path = paths[0]
    check(record_path.parent == case.queue_dir(),
          "board default-serial record must live in install-reports.d")
    check(record_path.name == expected_uuid + ".json",
          "board default-serial record filename must be <app-uuid>.json: {}".format(
              record_path.name))
    info = record_path.lstat()
    check(stat.S_ISREG(info.st_mode) and stat.S_IMODE(info.st_mode) == 0o600,
          "board default-serial record must be a regular 0600 json file")
    check(not (case.state / "install-reports.json").exists(),
          "board default-serial check must not use the legacy aggregate queue")
    check(case.rejected_paths() == [],
          "board default-serial check must not create rejected records")
    try:
        entry = read_record(record_path)
    except Exception:
        raise AssertionError(
            "board default-serial queue record is not one valid event"
        ) from None
    check(isinstance(entry, dict), "board default-serial entry must be an object")
    check(set(entry.keys()) == {
        "id", "uuid", "device_hash", "package", "endpoint", "attempts",
        "next_attempt_at", "hash_version",
    }, "board default-serial queue record fields mismatch")
    check(entry.get("id") == expected_uuid and entry.get("uuid") == expected_uuid,
          "board default-serial record id/uuid must equal snapshot application uuid")
    check(entry.get("device_hash") == expected_hash,
          "board default-serial queue hash mismatch")
    check(entry.get("package") == package,
          "board default-serial queue package mismatch")
    check(entry.get("endpoint") == fixture.server.url(),
          "board default-serial queue endpoint mismatch")
    check(entry.get("attempts") == 0 and entry.get("next_attempt_at") == 0,
          "board default-serial queue initial retry state mismatch")
    check(entry.get("hash_version") == 1,
          "board default-serial queue hash_version mismatch")
    record_bytes = record_path.read_bytes()
    check(local_serial.encode("ascii") not in record_bytes.lower(),
          "board raw serial persisted in queue record")
    check(BOARD_RESPONSE_BODY not in record_bytes,
          "board response body persisted in queue record")

    calls = read_lines(log_path)
    check(calls == ["--user --no-block restart appstore.timer"],
          "board default-serial finalize must notify timer restart once")
    time.sleep(0.2)
    check(fixture.server.request_count() == 0,
          "board default-serial finalize must not send before tick")

    result = case.run(["--install-report-tick"], extra_env=extra_env, timeout=20)
    check(result.rc == 0, "board default-serial tick failed")
    requests = fixture.server.snapshot_requests()
    check(len(requests) == 1 and fixture.server.request_count() == 1,
          "board default-serial tick must send exactly one request")
    record = requests[0]
    check(record["method"] == "POST",
          "board default-serial request must use POST")
    check(record["path"] == "/v1/installations",
          "board default-serial request path mismatch")
    headers = record["headers"]
    check(headers.get("content-type") == "application/json",
          "board default-serial Content-Type mismatch")
    check(headers.get("user-agent") == REPORT_UA,
          "board default-serial User-Agent mismatch")
    body = record["body"]
    check(isinstance(body, bytes) and 0 < len(body) <= 1024,
          "board default-serial request body size invalid")
    try:
        parsed = json.loads(body.decode("utf-8"))
    except Exception:
        raise AssertionError(
            "board default-serial request body is not valid UTF-8 JSON"
        ) from None
    check(isinstance(parsed, dict) and set(parsed.keys()) == {
        "schema_version", "device_hash", "package", "uuid",
    }, "board default-serial request fields mismatch")
    check(type(parsed.get("schema_version")) is int and
          parsed.get("schema_version") == 1,
          "board default-serial schema_version must be numeric 1")
    check(parsed.get("device_hash") == expected_hash,
          "board default-serial request hash mismatch")
    check(parsed.get("package") == package,
          "board default-serial request package mismatch")
    check(parsed.get("uuid") == expected_uuid,
          "board default-serial request uuid mismatch")
    check(local_serial.encode("ascii") not in body.lower(),
          "board raw serial leaked into request body")
    check(local_serial.lower() not in record["path"].lower(),
          "board raw serial leaked into request path")
    for _, value in record["header_items"]:
        check(local_serial.lower() not in value.lower(),
              "board raw serial leaked into request headers")

    check(case.record_paths() == [],
          "board default-serial tick must delete the delivered record")
    check(not (case.state / "install-reports.json").exists(),
          "board default-serial tick must not create an aggregate queue")
    calls = read_lines(log_path)
    check(calls == [
        "--user --no-block restart appstore.timer",
        "--user --no-block stop appstore.timer",
    ], "board default-serial tick must deliver and then stop the timer once")

    result = case.run(["--install-report-tick"], extra_env=extra_env, timeout=20)
    check(result.rc == 0, "board default-serial second tick failed")
    check(fixture.server.request_count() == 1,
          "board default-serial second tick must not resend")
    check(case.record_paths() == [],
          "board default-serial second tick must keep queue empty")
    calls = read_lines(log_path)
    check(calls.count("--user --no-block restart appstore.timer") == 1,
          "board default-serial must notify timer restart exactly once")
    check(all(line in (
        "--user --no-block restart appstore.timer",
        "--user --no-block stop appstore.timer",
    ) for line in calls),
          "board default-serial must only invoke the fake logging systemctl")

    for output in ALL_OUTPUT_BYTES:
        _assert_board_identifier_free(
            output, local_serial, expected_hash, BOARD_RESPONSE_BODY,
            "backend output")
    for path in sorted(fixture.root.rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        try:
            data = path.read_bytes()
        except OSError:
            continue
        _assert_board_identifier_free(
            data, local_serial, expected_hash, BOARD_RESPONSE_BODY,
            "temporary file " + str(path.relative_to(fixture.root)))


def default_serial_closed_loop(fixture, local_serial):
    case = fixture.case("board-default-serial")
    case.env.pop("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE", None)
    case.set_serial(None)
    check("M5APPSTORE_INSTALL_REPORT_SERIAL_FILE" not in case.env,
          "board default-serial check must explicitly unset SERIAL_FILE")
    check(not case.serial_file.exists(),
          "board default-serial check must not leave a fake serial input")
    log_path = case.directory / "systemctl.log"
    fake = write_fake_systemctl(case.directory / "fake-systemctl", log_path)
    extra_env = {"M5APPSTORE_INSTALL_REPORT_TEST_SYSTEMCTL": str(fake)}
    _board_serial_closed_loop(
        fixture, case, local_serial, "board-default-pkg", "1.0.0",
        extra_env, log_path)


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


USAGE = (
    "usage: test_install_report_e2e.py <binary> [--case NAME ...] | "
    "test_install_report_e2e.py <binary> --default-serial-check"
)
CASE_NAMES = (
    "flow",
    "negative",
    "strict_package",
    "strict_uuid",
    "uuid_identity",
    "cross_device",
    "retry",
    "production_backoff",
    "permanent",
    "no_config_bad_serial",
    "retry_after_403",
    "response_body",
    "migration",
    "storage_isolation",
    "storage_edge",
    "timer_core",
    "timer_batch",
    "writeback_fault",
    "cli_locks",
    "same_name_replacement",
    "duplicate_merge",
    "legacy_local_hash",
    "ui_fallback",
    "ui_faults",
    "ui_cli_no_steal",
)
UI_HARNESS_CASES = {"ui_fallback", "ui_faults", "ui_cli_no_steal"}


class CliUsageError(ValueError):
    pass


def parse_test_args(argv):
    selected = set()
    default_serial_check = False
    index = 0
    while index < len(argv):
        arg = argv[index]
        if arg == "--default-serial-check":
            if default_serial_check:
                raise CliUsageError(
                    "--default-serial-check specified more than once")
            default_serial_check = True
            index += 1
            continue
        if arg == "--case":
            if index + 1 >= len(argv):
                raise CliUsageError("--case requires a case name")
            name = argv[index + 1]
            if not name or name.startswith("-"):
                raise CliUsageError("--case requires a case name")
            if name not in CASE_NAMES:
                raise CliUsageError("unknown --case name: " + name)
            selected.add(name)
            index += 2
            continue
        if arg.startswith("-"):
            raise CliUsageError("unknown option: " + arg)
        raise CliUsageError("unexpected argument: " + arg)
    if default_serial_check and selected:
        raise CliUsageError(
            "--default-serial-check cannot be combined with --case")
    return selected, default_serial_check


def check_independent_hash_vectors():
    check(hashlib.sha256((SERIAL_HASH_PREFIX + SERIAL_A_CLEAN).encode("ascii")).hexdigest() == HASH_A,
          "independent SHA-256 vector mismatch")
    check(hashlib.sha256((SERIAL_HASH_PREFIX + SERIAL_B_CLEAN).encode("ascii")).hexdigest() == HASH_B,
          "independent SHA-256 vector mismatch")
    check(hashlib.sha256(SERIAL_A_CLEAN.encode("ascii")).hexdigest() == OLD_HASH_A and
          HASH_A != OLD_HASH_A,
          "old and new device hash algorithms must differ")


def main():
    if len(sys.argv) < 2:
        print(USAGE, file=sys.stderr)
        return 2
    try:
        selected, default_serial_check = parse_test_args(sys.argv[2:])
    except CliUsageError as error:
        print("error: " + str(error), file=sys.stderr)
        print(USAGE, file=sys.stderr)
        return 2

    if default_serial_check:
        if not Path(sys.argv[1]).is_file():
            print("install report default-serial check failed: binary not found",
                  file=sys.stderr)
            return 2
        local_serial = read_local_board_serial()
        if local_serial is None:
            print("install report --default-serial-check skipped: "
                  "no valid board serial")
            return 77
        if not shutil.which("openssl"):
            print("install report --default-serial-check skipped: "
                  "openssl is required for test certificates")
            return 77
        check_independent_hash_vectors()
        fixture = Fixture(sys.argv[1])
        try:
            default_serial_closed_loop(fixture, local_serial)
        finally:
            fixture.close()
        print("install report --default-serial-check passed: {} checks".format(checks))
        return 0

    if not shutil.which("openssl"):
        print("install report e2e tests skipped: openssl is required for test certificates")
        return 0
    check_independent_hash_vectors()
    fixture = Fixture(sys.argv[1])
    ui_harness = os.environ.get("APPSTORE_UI_TEST_HARNESS", "")

    def want(name):
        return not selected or name in selected

    checks_before_cases = checks
    try:
        if want("flow"):
            flow_case(fixture)
        if want("negative"):
            negative_case(fixture)
        if want("strict_package"):
            strict_package_case(fixture)
        if want("strict_uuid"):
            strict_uuid_case(fixture)
        if want("uuid_identity"):
            uuid_identity_case(fixture)
        if want("cross_device"):
            cross_device_case(fixture)
        if want("retry"):
            retry_case(fixture)
        if want("production_backoff"):
            production_backoff_case(fixture)
        if want("permanent"):
            permanent_case(fixture)
        if want("no_config_bad_serial"):
            no_config_and_bad_serial_case(fixture)
        if want("retry_after_403"):
            retry_after_and_403_case(fixture)
        if want("response_body"):
            response_body_case(fixture)
        if want("migration"):
            migration_case(fixture)
        if want("storage_isolation"):
            storage_isolation_case(fixture)
        if want("storage_edge"):
            storage_edge_cases(fixture)
        if want("timer_core"):
            timer_core_case(fixture)
        if want("timer_batch"):
            timer_batch_case(fixture)
        if want("writeback_fault"):
            writeback_fault_case(fixture)
        if want("cli_locks"):
            cli_lock_and_snapshot_cases(fixture)
        if want("same_name_replacement"):
            same_name_replacement_case(fixture)
        if want("duplicate_merge"):
            duplicate_merge_case(fixture)
        if want("legacy_local_hash"):
            legacy_local_hash_case(fixture)
        if want("ui_fallback"):
            ui_fallback_cases(fixture, ui_harness)
        if want("ui_faults"):
            if ui_harness:
                for fault_kind in ("lock", "write"):
                    for status in (200, 422):
                        ui_fault_terminal_case(
                            fixture, ui_harness, fault_kind, status)
                    ui_fault_retry_case(fixture, ui_harness, fault_kind)
                ui_replaced_record_case(fixture, ui_harness)
            else:
                print("UI worker harness cases skipped: APPSTORE_UI_TEST_HARNESS not set")
        if want("ui_cli_no_steal"):
            if ui_harness:
                for fault_kind in ("lock", "write"):
                    ui_cli_summary_pending_case(
                        fixture, ui_harness, fault_kind)
            else:
                print("UI worker harness cases skipped: APPSTORE_UI_TEST_HARNESS not set")
        leak_scan(fixture)
    finally:
        fixture.close()
    if selected and not ui_harness and selected <= UI_HARNESS_CASES:
        print("install report e2e tests skipped: selected cases require "
              "APPSTORE_UI_TEST_HARNESS")
        return 77
    if checks == checks_before_cases:
        print("install report e2e tests failed: no checks executed",
              file=sys.stderr)
        return 1
    print("install report e2e tests passed: {} checks".format(checks))
    return 0


if __name__ == "__main__":
    sys.exit(main())
