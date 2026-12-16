#!/usr/bin/env python3
"""
Pack the website (../index.html) into web_page.h so the ESP32 can serve it.

Run this again whenever index.html changes, then re-upload the sketch:

    python3 make_web_page.py

The page is gzip-compressed (about a quarter of the size), which also makes
it load faster on a phone joined to the board's Wi-Fi.
"""
import gzip
from pathlib import Path

here = Path(__file__).resolve().parent
source = here.parent / "index.html"
target = here / "web_page.h"

html = source.read_bytes()
packed = gzip.compress(html, compresslevel=9, mtime=0)  # mtime=0: same input, same output

rows = []
for i in range(0, len(packed), 20):
    rows.append("  " + ", ".join(f"0x{b:02x}" for b in packed[i:i + 20]) + ",")

target.write_text(
    "// Made by make_web_page.py from ../index.html. Don't edit by hand:\n"
    "// change index.html, then run  python3 make_web_page.py  again.\n"
    "#pragma once\n"
    "#include <Arduino.h>\n\n"
    f"const size_t WEB_PAGE_GZ_LEN = {len(packed)};  // {len(html)} bytes before compression\n"
    "const uint8_t WEB_PAGE_GZ[] PROGMEM = {\n"
    + "\n".join(rows)
    + "\n};\n"
)
print(f"{source.name}: {len(html):,} bytes -> {target.name}: {len(packed):,} bytes compressed")
