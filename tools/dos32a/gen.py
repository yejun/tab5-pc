#!/usr/bin/env python3
"""gen.py : vendor/dos32a/dos32a.exe as firmware/tab5_386/src/t386_dos32a_exe.h (the image the swap puts in memory)."""
import os, struct
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
d = open(os.path.join(root, "vendor/dos32a/dos32a.exe"), "rb").read()
(mz, cblp, cp, crlc, cparhdr, minalloc, maxalloc, ss, sp, csum, ip, cs, lfarlc) = struct.unpack_from("<2s12H", d)
assert mz == b"MZ" and cp * 512 - ((512 - cblp) if cblp else 0) == len(d)
out = ["// DOS/32A 9.1.2 (vendor/dos32a/dos32a.exe, licence beside it), made by tools/dos32a/gen.py: the whole file",
       "// with its MZ header. Copyright (C) 1996-2006 by Narech K.",
       "// T386_D32_EXTERN: only its declaration (the firmware: the bytes are t386_d32_data.c's, in flash, not beside",
       "// the emulator's code in PSRAM, where tools/xip.ld would put a constant of the emulator's own file).",
       "#ifdef T386_D32_EXTERN",
       f"extern const unsigned char t386_dos32a_exe[{len(d)}];",
       "#else",
       "#ifndef T386_D32_DATA",
       "#define T386_D32_DATA static",
       "#endif",
       f"T386_D32_DATA const unsigned char t386_dos32a_exe[{len(d)}] = {{"]
for i in range(0, len(d), 20):
    out.append("\t" + ", ".join("0x%02x" % b for b in d[i:i + 20]) + ",")
out.append("};")
out.append("#endif")
open(os.path.join(root, "firmware/tab5_386/src/t386_dos32a_exe.h"), "w").write("\n".join(out) + "\n")
print(f"{len(d)} bytes: header {cparhdr * 16}, {crlc} relocations at {lfarlc}, cs:ip {cs:04x}:{ip:04x}, ss:sp {ss:04x}:{sp:04x}, "
      f"min {minalloc:04x}")
