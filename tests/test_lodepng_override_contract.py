# SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
#
# SPDX-License-Identifier: MIT

"""Issue #21: Store must build its patched lodepng.c instead of the SDK copy."""

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
LOCAL = ROOT / "main/lvgl/lodepng.c"
SCONS = (ROOT / "main/SConstruct").read_text(encoding="utf-8")

assert LOCAL.is_file(), "missing local lodepng override"
SRC = LOCAL.read_text(encoding="utf-8")

head = SRC[:2500]
assert "SPDX-License-Identifier: Zlib" in head
assert "Altered source version" in head
assert "Copyright (c) 2005-2023 Lode Vandevenne" in head
assert "AppStore local override" in head
assert "#21" in head
assert "APPLaunch local override" not in head
assert "LVGL-LICENSE.txt" not in head

start = SRC.index("static void decodeGeneric(")
end = SRC.index("unsigned lodepng_decode(", start)
body = SRC[start:end]
assert "unsigned bpp = lodepng_get_bpp(&state->info_png.color);" in body
assert "size_t stride = LODEPNG_MAX((size_t)4u * *w, raw_row);" in body
assert "if(stride > 0xFFFFFFFFu / *h) state->error = 92;" in body
assert "LV_COLOR_FORMAT_ARGB8888, (uint32_t)stride);" in body
assert "LV_COLOR_FORMAT_ARGB8888, 4 * *w);" not in body
assert body.index("(uint32_t)stride);") < body.index("postProcessScanlines(decoded->data")

block_start = SCONS.index("lvgl_component = list(filter(")
block = SCONS[block_start:SCONS.index("if FREETYPE_INCLUDE:", block_start)]
assert 'Glob("lvgl/lodepng.c")' in block
assert "if not local_lvgl_override_srcs:" in block
assert "raise RuntimeError(" in block
assert "if Path(str(src)).name not in local_lvgl_override_names" in block
assert block.index("not in local_lvgl_override_names") < block.index(
    "lvgl_component[\"SRCS\"] += local_lvgl_override_srcs")
assert "os.environ[\"SDK_PATH\"]" in block
assert '"github_source/lvgl/lvgl_9_5/lvgl/src/libs/lodepng"' in block
assert "[AppStore] lvgl override active: main/lvgl/lodepng.c replaces SDK src/libs/lodepng/lodepng.c (#21)" in block

assert not re.search(r"SRCS\"\]\s*\+?=.*lodepng\.c", SCONS)
assert "github_source/lvgl/lvgl_9_5/lvgl/src/libs/lodepng/lodepng.c" not in SCONS
assert "lodepng.h" not in {p.name for p in (ROOT / "main/lvgl").iterdir()}


if __name__ == "__main__":
    pass
