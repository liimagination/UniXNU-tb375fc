#!/usr/bin/env python3
"""Build a TB375FC vendor_boot v4 probe without discarding stock fragments."""
import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / 'upstream/scripts'))
from unixnu import vendor_boot


def fragments(parts):
    table = parts['table']
    count, entry = parts['table_count'], parts['table_entry']
    if entry != 108 or count * entry != len(table):
        raise ValueError('unexpected v4 fragment table geometry')
    rows = [struct.unpack_from('<III', table, i * entry) for i in range(count)]
    offset = 0
    for size, start, _ in rows:
        if size == 0 or start != offset:
            raise ValueError('stock fragments must cover the ramdisk in table order')
        offset += size
    if offset != len(parts['ramdisk']):
        raise ValueError('fragment sizes do not cover the stock ramdisk')
    return rows


def pack(stock, fat):
    parts = vendor_boot.parse(stock)
    original_rows = fragments(parts)
    # The upstream packer otherwise overwrites each table entry with one
    # replacement span. Keep the original table and edit only affected fields.
    if vendor_boot.pack(dict(parts, table_count=0), parts['ramdisk'])[0] != stock:
        raise ValueError('stock image did not round-trip byte for byte')
    platform = [i for i, (_, _, kind) in enumerate(original_rows) if kind == 1]
    if len(platform) != 1:
        raise ValueError('expected one PLATFORM fragment')
    if len(fat) < 512 or len(fat) % 512 or fat[510:512] != b'\x55\xaa':
        raise ValueError('expected a whole FAT volume in 512-byte sectors')

    index = platform[0]
    size, start, _ = original_rows[index]
    boundary = start + size
    ramdisk = parts['ramdisk']
    # Align the start of the FAT to four bytes for the firmware scan.
    padding = bytes(-boundary % 4)
    insertion = padding + fat
    table = bytearray(parts['table'])
    for i, (length, offset, _) in enumerate(original_rows):
        if i == index:
            struct.pack_into('<I', table, i * 108, length + len(insertion))
        elif i > index:
            struct.pack_into('<I', table, i * 108 + 4, offset + len(insertion))
    new_ramdisk = ramdisk[:boundary] + insertion + ramdisk[boundary:]
    image, layout = vendor_boot.pack(dict(parts, table=table, table_count=0), new_ramdisk)
    if layout['vbmeta_offset'] + len(parts['vbmeta']) > len(stock) - 64:
        raise ValueError('new layout overlaps the partition footer')

    result = vendor_boot.parse(image)
    for key in ('dtb', 'bootconfig', 'vbmeta', 'ramdisk_address'):
        if result[key] != parts[key]:
            raise ValueError(f'{key} changed unexpectedly')
    rows = fragments(result)
    for (length, offset, _), (_, new_offset, _) in zip(original_rows, rows):
        if ramdisk[offset:offset + length] != result['ramdisk'][new_offset:new_offset + length]:
            raise ValueError('a stock fragment changed')
    fat_offset = boundary + len(padding)
    if result['ramdisk'][fat_offset:fat_offset + len(fat)] != fat:
        raise ValueError('FAT readback mismatch')
    return image, dict(layout, original_fragments=original_rows, fragments=rows,
                       fat_offset_in_ramdisk=fat_offset, fat_bytes=len(fat),
                       original_vbmeta_preserved=True, avb_resigned=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stock', type=Path)
    parser.add_argument('fat', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    stock = args.stock.read_bytes()
    fat = args.fat.read_bytes()
    image, report = pack(stock, fat)
    digest = lambda data: hashlib.sha256(data).hexdigest()
    report.update(stock_sha256=digest(stock), image_sha256=digest(image),
                  fat_sha256=digest(fat), image_bytes=len(image), hardware_tested=False)
    with args.output.open('xb') as stream:
        stream.write(image)
    args.output.with_suffix('.json').write_text(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
