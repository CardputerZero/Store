#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

import hashlib
import json
import os
import pty
import shutil
import signal
import sys
import tempfile
import time


def wait_file(path, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


def wait_child(pid, timeout):
    deadline = time.time() + timeout
    while time.time() < deadline:
        waited, status = os.waitpid(pid, os.WNOHANG)
        if waited == pid:
            if os.WIFEXITED(status):
                return os.WEXITSTATUS(status)
            if os.WIFSIGNALED(status):
                return -os.WTERMSIG(status)
            return -255
        time.sleep(0.05)
    try:
        os.kill(pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    try:
        os.waitpid(pid, 0)
    except ChildProcessError:
        pass
    return None


def spawn_helper(binary, args, env, use_pty, fake_sudo_pid_file=None):
    if use_pty:
        pid, master = pty.fork()
        if pid == 0:
            if fake_sudo_pid_file is None:
                os.execve(binary, [binary] + args, env)
            signal.signal(signal.SIGHUP, signal.SIG_IGN)
            helper_pid = os.fork()
            if helper_pid == 0:
                os.execve(binary, [binary] + args, env)
            with open(fake_sudo_pid_file, "w", encoding="utf-8") as handle:
                handle.write(f"{helper_pid}\n")

            def forward(signum, frame):
                try:
                    os.kill(helper_pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass

            signal.signal(signal.SIGTERM, forward)
            while True:
                try:
                    waited, status = os.waitpid(helper_pid, 0)
                    break
                except InterruptedError:
                    continue
            if os.WIFEXITED(status):
                os._exit(os.WEXITSTATUS(status))
            os._exit(128 + os.WTERMSIG(status))
        return pid, master
    pid = os.fork()
    if pid == 0:
        devnull = os.open(os.devnull, os.O_RDWR)
        os.dup2(devnull, 0)
        os.dup2(devnull, 1)
        os.dup2(devnull, 2)
        os.close(devnull)
        os.execve(binary, [binary] + args, env)
    return pid, None


def main():
    if len(sys.argv) != 2:
        print("usage: test_package_helper_detach.py <AppStore-binary>", file=sys.stderr)
        return 2
    if os.geteuid() != 0:
        print("package helper detach tests skipped: root is required")
        return 0
    binary = os.path.abspath(sys.argv[1])
    if not os.path.isfile(binary):
        print(f"missing Store binary: {binary}", file=sys.stderr)
        return 1
    root = tempfile.mkdtemp(prefix="appstore-detach-test.")
    try:
        bindir = os.path.join(root, "bin")
        state_dir = os.path.join(root, "state")
        cache_dir = os.path.join(root, "cache")
        app_root = os.path.join(root, "app-root")
        for path in (bindir, state_dir, cache_dir, os.path.join(app_root, "applications")):
            os.makedirs(path)
        deb = os.path.join(root, "demo.deb")
        with open(deb, "wb") as handle:
            handle.write(b"fake deb payload\n")
        md5 = hashlib.md5(open(deb, "rb").read()).hexdigest()
        pending = os.path.join(state_dir, "pending-package.json")
        fake_state = os.path.join(root, "package-state")
        fake_started = os.path.join(root, "dpkg-started")
        fake_sleep = os.path.join(root, "dpkg-sleep")

        def write_script(name, content):
            path = os.path.join(bindir, name)
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(content)
            os.chmod(path, 0o755)

        write_script(
            "dpkg-deb",
            """#!/bin/sh
set -eu
case "$3" in
    Package) printf 'demo-package\\n' ;;
    Version) printf '1.2.0\\n' ;;
    Pre-Depends|Depends) : ;;
    *) exit 1 ;;
esac
""",
        )
        write_script(
            "dpkg-query",
            """#!/bin/sh
set -eu
if [ "$1" = -L ]; then
    printf '/usr/bin/demo-package\\n'
    exit 0
fi
if [ -f "$FAKE_STATE" ]; then
    printf 'ii \\t1.2.0\\n'
    exit 0
fi
printf 'dpkg-query: no packages found matching demo-package\\n' >&2
exit 1
""",
        )
        write_script(
            "dpkg",
            """#!/bin/sh
set -eu
printf '%s\\n' "$*" >> "$FAKE_LOG"
touch "$FAKE_STARTED"
sleep "$(cat "$FAKE_SLEEP")"
printf 'installed\\n' > "$FAKE_STATE"
""",
        )
        env = dict(os.environ)
        env["M5APPSTORE_INSTALL_REPORT_URL"] = ""
        env.update(
            {
                "PATH": bindir + ":" + env.get("PATH", "/usr/bin:/bin"),
                "M5APPSTORE_STATE_DIR": state_dir,
                "M5APPSTORE_CACHE_DIR": cache_dir,
                "M5APPSTORE_APP_ROOT": app_root,
                "FAKE_STATE": fake_state,
                "FAKE_STARTED": fake_started,
                "FAKE_SLEEP": fake_sleep,
                "FAKE_LOG": os.path.join(root, "dpkg.log"),
            }
        )

        def write_pending(transaction):
            with open(fake_sleep, "w", encoding="utf-8") as handle:
                handle.write("1\n")
            for path in (fake_state, fake_started, pending):
                if os.path.exists(path):
                    os.remove(path)
            payload = {
                "schema_version": 2,
                "transaction_id": transaction,
                "action": "install",
                "app_id": "a0d1f132-016d-54f3-9a46-9eda6c93fb0a",
                "package": "demo-package",
                "previously_installed": False,
                "previous_version": "",
                "expected_package_version": "1.2.0",
                "deb_path": deb,
                "expected_md5": md5,
                "helper_completed": False,
                "app_snapshot": {
                    "uuid": "a0d1f132-016d-54f3-9a46-9eda6c93fb0a",
                    "share_code": "demo",
                    "title": "Demo",
                    "version": "1.2.0",
                    "download": {"package": "demo-package"},
                },
            }
            with open(pending, "w", encoding="utf-8") as handle:
                json.dump(payload, handle)
            return payload

        helper_args = [
            "--package-helper",
            "install",
            "--package-value",
            deb,
            "--package-transaction",
            "",
            "--package-pending-path",
            pending,
        ]

        write_pending("tx-pty")
        helper_args[5] = "tx-pty"
        helper_pid_file = os.path.join(root, "helper.pid")
        pid, master = spawn_helper(binary, helper_args, env, use_pty=True, fake_sudo_pid_file=helper_pid_file)
        if not wait_file(fake_started, 4):
            print("helper did not start fake dpkg under pty", file=sys.stderr)
            return 1
        helper_pid = int(open(helper_pid_file, encoding="utf-8").read().strip())
        os.close(master)
        try:
            os.kill(pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        rc = wait_child(pid, 5)
        if rc != -signal.SIGKILL:
            print(f"helper did not terminate its sudo parent quickly: rc={rc}", file=sys.stderr)
            return 1
        deadline = time.time() + 5
        completed = {}
        while time.time() < deadline:
            try:
                with open(pending, encoding="utf-8") as handle:
                    completed = json.load(handle)
                if completed.get("helper_completed"):
                    break
            except (OSError, ValueError):
                pass
            time.sleep(0.05)
        if not completed.get("helper_completed"):
            print("helper exited without recording completion after pty hangup", file=sys.stderr)
            return 1
        deadline = time.time() + 2
        alive = True
        while time.time() < deadline:
            try:
                os.kill(helper_pid, 0)
            except ProcessLookupError:
                alive = False
                break
            except PermissionError:
                alive = False
                break
            time.sleep(0.05)
        if alive:
            print("helper was still running after completing", file=sys.stderr)
            return 1
        if not os.path.exists(fake_state):
            print("fake dpkg did not finish after pty hangup", file=sys.stderr)
            return 1

        write_pending("tx-cancel")
        helper_args[5] = "tx-cancel"
        with open(fake_sleep, "w", encoding="utf-8") as handle:
            handle.write("20\n")
        pid, master = spawn_helper(binary, helper_args, env, use_pty=True)
        if not wait_file(fake_started, 4):
            print("helper did not start fake dpkg for cancel test", file=sys.stderr)
            return 1
        cancel_marker = os.path.join(state_dir, "package-cancel")
        with open(cancel_marker, "w", encoding="utf-8") as handle:
            handle.write("tx-cancel\n")
        cancelled_at = time.time()
        rc = wait_child(pid, 4)
        if master is not None:
            os.close(master)
        if rc is None or rc == 0:
            print(f"cancel marker did not stop helper promptly: rc={rc}", file=sys.stderr)
            return 1
        if time.time() - cancelled_at >= 4:
            print("helper cancel took too long", file=sys.stderr)
            return 1
        if os.path.exists(fake_state):
            print("cancelled install still marked the package installed", file=sys.stderr)
            return 1
        if os.path.exists(pending):
            print("cancelled unchanged transaction left pending behind", file=sys.stderr)
            return 1
        print("package helper detach tests passed")
        return 0
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
