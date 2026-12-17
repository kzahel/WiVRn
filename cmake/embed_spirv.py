"""Write a SPIR-V module as 32-bit words for C++ inclusion."""

import struct
import sys
from pathlib import Path


source, destination = map(Path, sys.argv[1:])
module = source.read_bytes()
words = (f"0x{word:08x},\n" for word, in struct.iter_unpack("<I", module))
destination.write_text("".join(words), encoding="ascii")
