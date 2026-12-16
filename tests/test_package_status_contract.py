# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
#
# SPDX-License-Identifier: MIT

from pathlib import Path

root = Path(__file__).resolve().parents[1]
app = (root / "main/ui/appstore.cpp").read_text(encoding="utf-8")
client = (root / "main/interface/appstore_client.cpp").read_text(encoding="utf-8")

start = app.index("void AppStoreApp::refresh()")
end = app.index("\nbool AppStoreApp::poll_screenshots()", start)
refresh_body = app[start:end]
assert "request_package_status()" in refresh_body
assert "request_summary()" not in refresh_body
assert "load_package_status()" in app
assert "--package-status" in client
assert "parse_package_status(output)" in client
