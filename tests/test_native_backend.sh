#!/bin/sh
# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
# SPDX-License-Identifier: MIT

set -eu

# Isolate successful-install reporting: never let an unset environment fall
# back to the production endpoint from this test entry point.
M5APPSTORE_INSTALL_REPORT_URL=
export M5APPSTORE_INSTALL_REPORT_URL

project_dir=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
binary=${1:-"$project_dir/dist/M5CardputerZero-AppStore"}
test_root=$(mktemp -d "${TMPDIR:-/tmp}/appstore-native-test.XXXXXX")
trap 'rm -rf -- "$test_root"' EXIT HUP INT TERM

mkdir -p "$test_root/bin" "$test_root/cache" "$test_root/state" "$test_root/root/applications"
deb="$test_root/demo_1.2.0_arm64.deb"
printf 'fake deb payload\n' > "$deb"
md5=$(md5sum "$deb" | cut -d' ' -f1)
sha256=$(sha256sum "$deb" | cut -d' ' -f1)

cat > "$test_root/registry.json" <<EOF
{"apps":[{"uuid":"a0d1f132-016d-54f3-9a46-9eda6c93fb0a","share_code":"demo","title":"Demo","version":"1.2.0","review_status":"approved","download":{"type":"deb","package":"demo-package","url":"https://example.invalid/demo.deb","md5":"$md5","sha256":"$sha256"},"app":{"applaunch":{"desktop_entry":"applications/demo.desktop","exec":"/usr/bin/demo-package"}}}]}
EOF

cat > "$test_root/bin/curl" <<'EOF'
#!/bin/sh
set -eu
output=
url=
proto=
redir=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -o) output=$2; shift 2 ;;
        --proto) proto=$2; shift 2 ;;
        --proto-redir) redir=$2; shift 2 ;;
        -A|--connect-timeout|--max-time|-C) shift 2 ;;
        -*) shift ;;
        *) url=$1; shift ;;
    esac
done
[ "$proto" = "=https" ] || exit 97
[ "$redir" = "=https" ] || exit 98
if [ "${FAKE_CURL_FAIL:-0}" = 1 ]; then exit 22; fi
case "$url" in
    *demo.deb*) cp "$FAKE_DEB" "$output" ;;
    *) cp "$FAKE_REGISTRY" "$output" ;;
esac
EOF
cat > "$test_root/bin/dpkg-query" <<'EOF'
#!/bin/sh
set -eu
if [ -n "${FAKE_DPKG_LOCALE_LOG:-}" ]; then printf '%s\n' "${LC_ALL:-}" >> "$FAKE_DPKG_LOCALE_LOG"; fi
if [ "$1" = -L ]; then printf '/usr/bin/demo-package\n'; exit 0; fi
if [ "${FAKE_DPKG_LOCALE:-}" = zh ]; then
    printf 'dpkg-query: 没有找到与 demo-package 相匹配的软件包\n' >&2
    exit 1
fi
# The catalog lists every package in one call: -f starts with ${Package} and no name is given.
case "$2" in
    *'${Package}'*) if [ -f "$FAKE_PACKAGE_STATE" ]; then printf 'demo-package\tii \t1.2.0\n'; fi; exit 0 ;;
esac
if [ -f "$FAKE_PACKAGE_STATE" ]; then printf 'ii \t1.2.0\n'; exit 0; fi
printf 'dpkg-query: no packages found matching demo-package\n' >&2
exit 1
EOF
cat > "$test_root/bin/dpkg-deb" <<'EOF'
#!/bin/sh
set -eu
case "$3" in
    Package) printf 'demo-package\n' ;;
    Version) printf '1.2.0\n' ;;
    Pre-Depends|Depends) : ;;
    *) exit 1 ;;
esac
EOF
chmod +x "$test_root/bin/curl" "$test_root/bin/dpkg-query" "$test_root/bin/dpkg-deb"

export PATH="$test_root/bin:$PATH"
export TZ=Asia/Shanghai
export FAKE_DEB="$deb" FAKE_REGISTRY="$test_root/registry.json"
export FAKE_PACKAGE_STATE="$test_root/package-installed"
export M5APPSTORE_STATE_DIR="$test_root/state"
export M5APPSTORE_CACHE_DIR="$test_root/cache"
export M5APPSTORE_APP_ROOT="$test_root/root"
export M5APPSTORE_HTTP_TRANSPORT=curl

sync_output=$($binary --sync)
printf '%s\n' "$sync_output" | grep -q '^SYNC[[:space:]]1[[:space:]]0[[:space:]]0[[:space:]]1'
summary_output=$($binary --summary)
printf '%s\n' "$summary_output" | grep -q '^APP[[:space:]]a0d1f132-016d-54f3-9a46-9eda6c93fb0a[[:space:]]Demo'

FAKE_CURL_FAIL=1 $binary --sync | grep -q '^SYNC[[:space:]]0[[:space:]]1[[:space:]]0[[:space:]]1'

# Regression: a Chinese dpkg-query diagnostic (rc=1) must still count as
# "not installed", and the child process must be forced to LC_ALL=C.
export FAKE_DPKG_LOCALE_LOG="$test_root/dpkg-locale.log"
: > "$FAKE_DPKG_LOCALE_LOG"
FAKE_DPKG_LOCALE=zh $binary --prepare-package install a0d1f132-016d-54f3-9a46-9eda6c93fb0a |
    grep -q '^PACKAGE_JOB[[:space:]]install'
test "$(head -n 1 "$FAKE_DPKG_LOCALE_LOG")" = C
rm -f "$test_root/state/pending-package.json"

job=$($binary --prepare-package install a0d1f132-016d-54f3-9a46-9eda6c93fb0a)
printf '%s\n' "$job" | grep -q '^PACKAGE_JOB[[:space:]]install'
tx=$(printf '%s\n' "$job" | awk -F '\t' '/^PACKAGE_JOB/{print $6}')
test -n "$tx"
if $binary --finalize-package install a0d1f132-016d-54f3-9a46-9eda6c93fb0a "$tx" > "$test_root/early-finalize"; then
    echo 'finalize unexpectedly succeeded before helper completion' >&2
    exit 1
fi
grep -q 'helper completion was not recorded' "$test_root/early-finalize"

sed -i 's/"helper_completed": false/"helper_completed": true/' "$test_root/state/pending-package.json"
touch "$FAKE_PACKAGE_STATE"
$binary --finalize-package install a0d1f132-016d-54f3-9a46-9eda6c93fb0a "$tx" | grep -q '^PACKAGE_RESULT[[:space:]]install[[:space:]]a0d1f132-016d-54f3-9a46-9eda6c93fb0a[[:space:]]demo-package[[:space:]]1.2.0'
$binary --finalize-package install a0d1f132-016d-54f3-9a46-9eda6c93fb0a "$tx" | grep -q '^PACKAGE_RESULT[[:space:]]install[[:space:]]a0d1f132-016d-54f3-9a46-9eda6c93fb0a[[:space:]]demo-package[[:space:]]1.2.0'
python3 - "$test_root/state/installed.json" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as source:
    installed = json.load(source)
assert installed["a0d1f132-016d-54f3-9a46-9eda6c93fb0a"]["files"] == ["/usr/bin/demo-package"]
PY

echo 'native backend integration tests passed'
