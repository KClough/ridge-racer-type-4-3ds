#!/usr/bin/env python3
"""Pull the code R4 runs out of the user's disc image (USA, SLUS-00797, one MODE2/2352 track).

Writes into OUT (default: native/data/disc, never published):
  SLUS_007.97              the main executable
  ovl_<id>.bin             the 9 code modules of R4.BIN (entries 659-668), each loaded at 0x801149A8
  r4bin_toc.txt            entry number, start sector, size of every R4.BIN entry
"""
import os
import struct
import sys

SECTOR = 2352
MODULE_ENTRIES = [659, 660, 661, 662, 663, 665, 666, 667, 668]


def read_sector(f, lba):
    f.seek(lba * SECTOR)
    raw = f.read(SECTOR)
    return raw[24:24 + 2048]


def read_file(f, lba, size):
    out = bytearray()
    for i in range((size + 2047) // 2048):
        out += read_sector(f, lba + i)
    return bytes(out[:size])


def iso_files(f):
    pvd = read_sector(f, 16)
    assert pvd[1:6] == b'CD001', 'not an ISO 9660 data track'
    root = pvd[156:156 + 34]
    files = {}
    data = read_file(f, struct.unpack('<I', root[2:6])[0], struct.unpack('<I', root[10:14])[0])
    i = 0
    while i < len(data):
        length = data[i]
        if length == 0:
            i = (i // 2048 + 1) * 2048
            continue
        rec = data[i:i + length]
        i += length
        name = rec[33:33 + rec[32]]
        if name in (b'\x00', b'\x01'):
            continue
        files[name.decode('ascii').split(';')[0]] = (struct.unpack('<I', rec[2:6])[0],
                                                     struct.unpack('<I', rec[10:14])[0])
    return files


def main():
    if len(sys.argv) < 2:
        sys.exit('usage: extract.py DISC.bin [OUT]')
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), '..', 'data', 'disc')
    os.makedirs(out, exist_ok=True)
    with open(sys.argv[1], 'rb') as f:
        files = iso_files(f)
        exe = read_file(f, *files['SLUS_007.97'])
        open(os.path.join(out, 'SLUS_007.97'), 'wb').write(exe)
        r4 = read_file(f, *files['R4.BIN'])
    count = struct.unpack('<I', r4[:4])[0]
    starts = struct.unpack('<%dI' % (count + 1), r4[4:8 + 4 * count])
    with open(os.path.join(out, 'r4bin_toc.txt'), 'w') as toc:
        for n in range(count):
            toc.write('%d %d %d\n' % (n, starts[n], (starts[n + 1] - starts[n]) * 2048))
    for n in MODULE_ENTRIES:
        body = r4[starts[n] * 2048:starts[n + 1] * 2048]
        mid = struct.unpack('<I', body[:4])[0]
        open(os.path.join(out, 'ovl_%02d.bin' % mid), 'wb').write(body)
        print('module id %2d: entry %d, %d bytes' % (mid, n, len(body)))
    print('exe %d bytes, R4.BIN %d entries' % (len(exe), count))


if __name__ == '__main__':
    main()
