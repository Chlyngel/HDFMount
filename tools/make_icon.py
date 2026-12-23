#!/usr/bin/env python3
"""Generate a classic AmigaOS 2.0/3.x 4-color WBTOOL .info icon for HDFMount."""

import struct
import sys

WIDTH = 54
HEIGHT = 36
DEPTH = 2

# Classic AmigaOS 2.0/3.x 4-color Workbench palette:
# 0 = grey (background), 1 = black, 2 = white, 3 = blue
NORMAL_ART = [
    "222222222222222222222222222222222222222222222222222221",
    "200000000000000000000000000000000000000000000000000011",
    "203333333333333333333333333333333333333333333333333011",
    "203323323222332222333333323332323323222332223333333011",
    "203323323233232333333233323332323323233233233333333011",
    "203322223233232223332223332323322223233233233333333011",
    "203323323233232333333233332323323323233233233333333011",
    "203323323222332333333333333233323323222333233333333011",
    "203333333333333333333333333333333333333333333333333011",
    "201111111111111111111111111111111111111111111111111011",
    "200000000000000000000000000000000000000000000000000011",
    "200001111111111111111111111111111111111111111110000011",
    "200012222222222222222222222222222222222222222221000011",
    "200122000000000000000000000000000000000000000022100011",
    "200120000111111110000000000000000222222222220002100011",
    "200120001333333331000000000000000211111111110002100011",
    "200120013322223333100000002000000200000000010002100011",
    "200120013200002333100000022200000211111111110002100011",
    "200120013201102333100000222220000000000000000002100011",
    "200120013201102333100000002000000222222222220002100011",
    "200120013322223333100000002000000211111111110002100011",
    "200120001333333331000002222200000200000000010002100011",
    "200120000111111110000000222000000211111111110002100011",
    "200120000000000000000000020000000000000000000002100011",
    "200122222222222222222222222222222222222222222222100011",
    "200111111111111111111111111111111111111111111111100011",
    "200120000000000000000000000000000000002220033302100011",
    "200120111111111111111111111111111100002310032302100011",
    "200120222222222222222222222222222200002210011102100011",
    "200120000000000000000000000000000000000000000002100011",
    "200011111111111111111111111111111111111111111111000011",
    "200000000000000000000000000000000000000000000000000011",
    "200000000000000000000000000000000000000000000000000011",
    "200000000000000000000000000000000000000000000000000011",
    "211111111111111111111111111111111111111111111111111111",
    "111111111111111111111111111111111111111111111111111111",
]


def make_selected(art):
    remap = {"0": "3", "3": "2", "2": "1", "1": "2"}
    out = []
    for y, row in enumerate(art):
        if y == 0:
            out.append("1" * WIDTH)
        elif y == HEIGHT - 1:
            out.append("2" * WIDTH)
        else:
            out.append("".join(remap[c] for c in row))
    return out


def encode_image(art):
    assert len(art) == HEIGHT
    words_per_row = (WIDTH + 15) // 16
    bytes_per_row = words_per_row * 2
    planes = [bytearray(bytes_per_row * HEIGHT) for _ in range(DEPTH)]

    for y, row in enumerate(art):
        assert len(row) == WIDTH, f"Row {y} width {len(row)} != {WIDTH}"
        for x, ch in enumerate(row):
            color = int(ch)
            byte_idx = y * bytes_per_row + (x // 8)
            bit_mask = 0x80 >> (x % 8)
            for p in range(DEPTH):
                if color & (1 << p):
                    planes[p][byte_idx] |= bit_mask

    hdr = struct.pack(">hhhhhIBBI", 0, 0, WIDTH, HEIGHT, DEPTH, 1, 0x03, 0x00, 0)
    return hdr + b"".join(planes)


def build_info(tooltypes, stack_size=32768):
    disk_obj = struct.pack(
        ">HH"
        "IhhhhHHHIIIIIHI"
        "BBIIIIIII",
        0xE310, 1,
        0, 0, 0, WIDTH, HEIGHT, 0x0006, 0x0003, 0x0001,
        1, 1, 0, 0, 0, 0, 1,
        3, 0, 0,
        1 if tooltypes else 0,
        0x80000000, 0x80000000,
        0, 0, stack_size,
    )
    assert len(disk_obj) == 78

    img_norm = encode_image(NORMAL_ART)
    img_sel = encode_image(make_selected(NORMAL_ART))

    tt_blob = bytearray()
    if tooltypes:
        tt_blob += struct.pack(">I", (len(tooltypes) + 1) * 4)
        for tt in tooltypes:
            raw = tt.encode("ascii") + b"\x00"
            tt_blob += struct.pack(">I", len(raw)) + raw

    return disk_obj + img_norm + img_sel + bytes(tt_blob)


def main():
    out_path = sys.argv[1] if len(sys.argv) > 1 else "HDFMount.info"
    data = build_info([
        "(DRIVE=HDF0)",
        "(FILE=DH1:Images/Disk.hdf)",
        "(READONLY=NO)",
        "DONOTWAIT",
    ])
    with open(out_path, "wb") as f:
        f.write(data)
    print(f"Wrote AmigaOS WBTOOL icon: {out_path} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
