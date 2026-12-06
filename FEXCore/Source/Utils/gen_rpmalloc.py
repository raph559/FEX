#!/usr/bin/env python3
import re
import sys
from pathlib import Path

src = Path(sys.argv[1]).read_text(encoding="utf-8")
dst = Path(sys.argv[2])

reps = [
    ("#define LARGE_BLOCK_SIZE_LIMIT (8 * 1024 * 1024)", "#define LARGE_BLOCK_SIZE_LIMIT (1 * 1024 * 1024)"),
    ("#define LARGE_SIZE_CLASS_COUNT 20", "#define LARGE_SIZE_CLASS_COUNT 8"),
    ("#define MEDIUM_PAGE_SIZE_SHIFT 22", "#define MEDIUM_PAGE_SIZE_SHIFT 20"),
    ("#define LARGE_PAGE_SIZE_SHIFT 26", "#define LARGE_PAGE_SIZE_SHIFT 22"),
    ("#define SPAN_SIZE (256 * 1024 * 1024)", "#define SPAN_SIZE (16 * 1024 * 1024)"),
]
for old, new in reps:
    assert old in src, f"Missing {old}"
    src = src.replace(old, new, 1)

src, n = re.subn(r"LCLASS\(65536\),[^}]+\};", "LCLASS(65536)};", src, count=1)
assert n == 1, "Failed to trim LCLASS tail"

if not dst.exists() or dst.read_text(encoding="utf-8") != src:
    dst.write_text(src, encoding="utf-8", newline="\n")
