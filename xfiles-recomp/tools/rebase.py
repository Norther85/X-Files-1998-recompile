#!/usr/bin/env python3
"""Map every module The X-Files Game runs to a fixed, non-overlapping VA.

XFILES.EXE is HyperBole's VirtualCinema engine (MSVC 4.2). It plays its
movies, and runs most of its Mac Toolbox calls, through Apple's QuickTime 3
for Windows (QTML): QuickTime.qts, from the QTW installer on CD 1, at its own
linked base 0x6E000000. The four language DLLs (XFILESC/E/S/T.DLL: resources
over the same small CRT) are all linked at 0x10000000, so each gets its own
base here. A static recompilation cannot relocate at run time: the lifted C
has every absolute address baked in. So each module is relocated here, once,
before disassembly, and the host maps each copy at exactly this base (MODULES
in src/runtime/host.c).

    py -3 tools/rebase.py            # game/ -> work/rebased/
"""
import os
import sys
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# module -> base. Keep in step with src/runtime/host.c.
MODULES = {
    'xfiles.exe':    0x00400000,   # linked base: unchanged
    'quicktime.qts': 0x6E000000,   # QuickTime 3.0 (QTML), linked base: unchanged
    'xfilese.dll':   0x10000000,   # English resources (linked at 0x10000000)
    'xfilesc.dll':   0x10100000,   # Chinese
    'xfiless.dll':   0x10200000,   # Spanish?
    'xfilest.dll':   0x10300000,   # the text DLL
}
# Byte patches applied to the relocated images, before lifting: (module, VA,
# the original bytes, the new ones). Each is checked against the original.
PATCHES = []


def rebase(raw, base):
    """The file's bytes with every HIGHLOW fixup applied for `base` (by hand:
    pefile's relocate_image() also rewrites the import thunks it parsed)."""
    pe = pefile.PE(data=raw)
    data = bytearray(pe.__data__)
    delta = (base - pe.OPTIONAL_HEADER.ImageBase) & 0xFFFFFFFF
    if delta:
        if not hasattr(pe, 'DIRECTORY_ENTRY_BASERELOC'):
            sys.exit('no relocations, cannot move to 0x%08X' % base)
        for blk in pe.DIRECTORY_ENTRY_BASERELOC:
            for e in blk.entries:
                if e.type == 3:                         # IMAGE_REL_BASED_HIGHLOW
                    off = pe.get_offset_from_rva(e.rva)
                    v = int.from_bytes(data[off:off + 4], 'little')
                    data[off:off + 4] = ((v + delta) & 0xFFFFFFFF).to_bytes(4, 'little')
                elif e.type != 0:
                    sys.exit('relocation type %d not handled' % e.type)
        off = pe.OPTIONAL_HEADER.get_file_offset() + 28  # ImageBase
        data[off:off + 4] = base.to_bytes(4, 'little')
    return bytes(data)


def find(game, name):
    for f in os.listdir(game):
        if f.lower() == name.lower():
            return os.path.join(game, f)
    sys.exit('%s not found in %s' % (name, game))


def main():
    game = os.path.join(ROOT, 'game')
    out = os.path.join(ROOT, 'work', 'rebased')
    os.makedirs(out, exist_ok=True)
    for name, base in MODULES.items():
        raw = open(find(game, name), 'rb').read()
        img = bytearray(rebase(raw, base))
        pe = pefile.PE(data=bytes(img))
        for mod, va, old, new in PATCHES:
            if mod != name:
                continue
            off = pe.get_offset_from_rva(va - base)
            if img[off:off + len(old)] != old:
                sys.exit('%s 0x%08X: expected %s, found %s' % (mod, va, old.hex(), img[off:off + len(old)].hex()))
            img[off:off + len(new)] = new
        open(os.path.join(out, name), 'wb').write(img)
        size = pefile.PE(data=bytes(img)).OPTIONAL_HEADER.SizeOfImage
        print('%-14s 0x%08X-0x%08X' % (name, base, base + size))


if __name__ == '__main__':
    main()
