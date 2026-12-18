#!/usr/bin/env python3
import gzip
import pathlib
import sys

src = pathlib.Path(sys.argv[1])
dst = pathlib.Path(sys.argv[2])
raw = src.read_bytes()
gz = gzip.compress(raw, compresslevel=9, mtime=0)

lines = [
    "// Auto-generated from web/index.html - do not edit manually",
    "#pragma once",
    "#include <stddef.h>",
    "#include <stdint.h>",
    f"static const size_t WEB_INDEX_HTML_GZ_LEN = {len(gz)};",
    "static const uint8_t WEB_INDEX_HTML_GZ[] = {",
]
for i in range(0, len(gz), 16):
    chunk = gz[i:i + 16]
    lines.append("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
lines.append("};")
lines.append("")
dst.write_text("\n".join(lines), encoding="utf-8")
print(f"Generated {dst} ({len(raw)} -> {len(gz)} bytes gzipped)")
