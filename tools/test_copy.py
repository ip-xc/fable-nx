"""Points a copy of fable.nro at a folder of its own on the SD card: test_copy.py in.nro out.nro sdmc:/switch/fable-test"""
import sys

src, dst, folder = sys.argv[1:4]
data = open(src, "rb").read()
old = b"sdmc:/switch/fable".ljust(64, b"\0")  # kDirField in switch/main.cpp
new = folder.encode()
if data.count(old) != 1 or len(new) > 63:
    sys.exit(f"field found {data.count(old)} times, new name {len(new)} bytes")
open(dst, "wb").write(data.replace(old, new.ljust(64, b"\0")))
