"""Writes a copy of the game's ELF whose section table separates code from data.

split_elf.py in.elf out.elf CODE_END      (hex guest address, first byte that is not code)
The loaded image is unchanged."""
import struct, sys
src, dst, end = sys.argv[1], sys.argv[2], int(sys.argv[3], 16)
d = bytearray(open(src, 'rb').read())
shoff = struct.unpack_from('<I', d, 32)[0]
phoff = struct.unpack_from('<I', d, 28)[0]
_, off, va, _, fsz, msz, _, _ = struct.unpack_from('<8I', d, phoff)
names = b'\0.shstrtab\0.text\0.data\0.bss\0'
while len(d) % 16: d.append(0)
n_off = len(d); d += names
while len(d) % 16: d.append(0)
table = len(d)
def sh(name, typ, flags, addr, o, size, align):
    return struct.pack('<10I', names.index(b'\0' + name) + 1 if name else 0, typ, flags, addr, o, size, 0, 0, align, 0)
d += sh(b'', 0, 0, 0, 0, 0, 0)
d += sh(b'.shstrtab', 3, 0, 0, n_off, len(names), 1)
d += sh(b'.text', 1, 6, va, off, end - va, 16)
d += sh(b'.data', 1, 3, end, off + end - va, va + fsz - end, 16)
d += sh(b'.bss', 8, 3, va + fsz, off + fsz, msz - fsz, 16)
struct.pack_into('<I', d, 32, table)
struct.pack_into('<HHH', d, 46, 40, 5, 1)
open(dst, 'wb').write(d)
