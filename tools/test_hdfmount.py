#!/usr/bin/env python3
"""
Automated verification suite for HDFMount (68000 AmigaOS executable) under vamos.
Tests Single-Partition HDF, Multi-Partition RDB HDF, Fixed VHD, Dynamic/Sparse VHD
(both Single-Partition and RDB), and raw unformatted images.
"""

import os
import shutil
import struct
import subprocess
import sys
import tempfile

AMITOOLS_BIN = "/Users/christianlyng/.gemini/antigravity/scratch/amitools-venv/bin"
XDFTOOL = os.path.join(AMITOOLS_BIN, "xdftool")
RDBTOOL = os.path.join(AMITOOLS_BIN, "rdbtool")
VAMOS   = os.path.join(AMITOOLS_BIN, "vamos")

PROJECT_DIR = "/Users/christianlyng/.gemini/antigravity/scratch/HDFMount"


def vhd_checksum(buf: bytearray, ck_offset: int) -> int:
    total = 0
    for i, b in enumerate(buf):
        if ck_offset <= i < ck_offset + 4:
            continue
        total += b
    return (~total) & 0xFFFFFFFF


def make_vhd_footer(virtual_size: int, disk_type: int, data_offset: int) -> bytes:
    """Create a standard 512-byte Microsoft 'conectix' VHD footer."""
    ftr = bytearray(512)
    total_secs = virtual_size // 512
    heads = 16
    secs = 32
    cyls = max(1, min(65535, total_secs // (heads * secs)))

    ftr[0:8] = b"conectix"
    struct.pack_into(">IIQ", ftr, 0x08, 0x00000002, 0x00010000, data_offset)
    struct.pack_into(">I4sI4s", ftr, 0x18, 0x30000000, b"amig", 0x00010000, b"Wi2k")
    struct.pack_into(">QQ", ftr, 0x28, virtual_size, virtual_size)
    struct.pack_into(">HBBI", ftr, 0x38, cyls, heads, secs, disk_type)
    ftr[0x44:0x54] = b"\x11\x22\x33\x44\x55\x66\x77\x88\x99\xAA\xBB\xCC\xDD\xEE\xFF\x01"

    ck = vhd_checksum(ftr, 0x40)
    struct.pack_into(">I", ftr, 0x40, ck)
    return bytes(ftr)


def convert_raw_to_fixed_vhd(raw_path: str, vhd_path: str) -> None:
    with open(raw_path, "rb") as f:
        raw = f.read()
    ftr = make_vhd_footer(len(raw), disk_type=2, data_offset=0xFFFFFFFFFFFFFFFF)
    with open(vhd_path, "wb") as f:
        f.write(raw)
        f.write(ftr)


def convert_raw_to_dynamic_vhd(raw_path: str, vhd_path: str, block_size: int = 524288) -> int:
    """Convert a raw image into a genuine sparse Dynamic VHD (Disk Type 3)."""
    with open(raw_path, "rb") as f:
        raw = f.read()

    virt_size = len(raw)
    assert virt_size % 512 == 0
    max_bat = (virt_size + block_size - 1) // block_size
    sec_per_blk = block_size // 512
    bmap_bytes = (((sec_per_blk + 7) // 8) + 511) & ~511

    ftr = make_vhd_footer(virt_size, disk_type=3, data_offset=512)

    bat_offset = 1536
    bat_bytes_padded = ((max_bat * 4) + 511) & ~511

    dyn = bytearray(1024)
    dyn[0:8] = b"cxsparse"
    struct.pack_into(">QQIII", dyn, 0x08,
                     0xFFFFFFFFFFFFFFFF,
                     bat_offset,
                     0x00010000,
                     max_bat,
                     block_size)
    struct.pack_into(">I", dyn, 0x24, vhd_checksum(dyn, 0x24))

    bat = [0xFFFFFFFF] * max_bat
    blocks_blob = bytearray()
    cur_file_off = bat_offset + bat_bytes_padded
    allocated_blocks = 0

    for b_idx in range(max_bat):
        chunk = raw[b_idx * block_size : (b_idx + 1) * block_size]
        if len(chunk) < block_size:
            chunk = chunk + bytes(block_size - len(chunk))
        if all(x == 0 for x in chunk):
            # Leave unallocated in BAT (0xFFFFFFFF)
            continue

        allocated_blocks += 1
        bat[b_idx] = cur_file_off // 512
        bmap = bytearray(bmap_bytes)
        for s in range(sec_per_blk):
            sec = chunk[s * 512 : (s + 1) * 512]
            if any(x != 0 for x in sec):
                bmap[s >> 3] |= (0x80 >> (s & 7))
        blocks_blob += bmap + chunk
        cur_file_off += bmap_bytes + block_size

    bat_raw = bytearray(bat_bytes_padded)
    for i in range(max_bat):
        struct.pack_into(">I", bat_raw, i * 4, bat[i])
    for i in range(max_bat * 4, bat_bytes_padded):
        bat_raw[i] = 0xFF

    with open(vhd_path, "wb") as f:
        f.write(ftr)
        f.write(dyn)
        f.write(bat_raw)
        f.write(blocks_blob)
        f.write(ftr)

    return allocated_blocks


def run_cmd(cmd, cwd="/tmp"):
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        print("CMD FAILED:", " ".join(cmd))
        print("STDOUT:\n", res.stdout)
        print("STDERR:\n", res.stderr)
        sys.exit(1)
    return res.stdout


def run_vamos_hdfmount(img_dir: str, *args: str) -> str:
    cmd = [
        VAMOS,
        "-q",
        "-V", f"work:{PROJECT_DIR}",
        "-V", f"imgs:{img_dir}",
        "work:HDFMount",
        *args,
    ]
    return run_cmd(cmd, cwd="/tmp")


def main():
    tmp_dir = tempfile.mkdtemp(prefix="hdfmount_test_", dir="/tmp")
    try:
        print(f"[1/6] Creating Single-Partition FFS Intl HDF in {tmp_dir}...")
        single_hdf = os.path.join(tmp_dir, "single.hdf")
        sample_txt = os.path.join(tmp_dir, "hello.txt")
        with open(sample_txt, "w", encoding="ascii") as f:
            f.write("Hello from Amiga HDF & VHD test!\n")

        run_cmd([XDFTOOL, single_hdf, "create", "size=2M", "+", "format", "AmigaGames", "ffs+intl", "+", "write", sample_txt, "Hello.txt"])

        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:single.hdf")
        print(out)
        assert "Container    : HDF" in out
        assert "Single-Partition Image" in out
        assert "DOS\\3 (FFS Intl)" in out
        assert "Vol: AmigaGames" in out

        print("[2/6] Creating Multi-Partition RDB HDF (2 partitions: Workbench31 & WorkVol)...")
        rdb_hdf = os.path.join(tmp_dir, "multi_rdb.hdf")
        run_cmd([
            RDBTOOL, rdb_hdf,
            "create", "size=8M", "+",
            "init", "+",
            "add", "size=3MB", "name=DH0", "dostype=DOS3", "+",
            "fill", "name=DH1", "dostype=DOS1",
        ])
        run_cmd([XDFTOOL, rdb_hdf, "open", "part=0", "+", "format", "Workbench31", "ffs+intl"])
        run_cmd([XDFTOOL, rdb_hdf, "open", "part=1", "+", "format", "WorkVol", "ffs"])

        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:multi_rdb.hdf")
        print(out)
        assert "Container    : HDF" in out
        assert "Rigid Disk Block (RDB / RDSK)" in out
        assert "Partitions (2):" in out
        assert "DH0" in out and "Vol: Workbench31" in out
        assert "DH1" in out and "Vol: WorkVol" in out

        print("[3/6] Creating Fixed VHD from Single-Partition HDF (+512-byte conectix footer)...")
        fixed_vhd = os.path.join(tmp_dir, "fixed.vhd")
        convert_raw_to_fixed_vhd(single_hdf, fixed_vhd)
        raw_len = os.path.getsize(single_hdf)
        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:fixed.vhd")
        print(out)
        assert "Container    : Fixed VHD" in out
        assert f"({raw_len} bytes)" in out
        assert f"({raw_len + 512} bytes)" in out
        assert "Vol: AmigaGames" in out

        print("[4/6] Creating Dynamic (Sparse) VHD from Single-Partition 8 MB image...")
        big_single = os.path.join(tmp_dir, "big_single.hdf")
        dyn_single = os.path.join(tmp_dir, "dyn_single.vhd")
        run_cmd([XDFTOOL, big_single, "create", "size=8M", "+", "format", "SparseAmiga", "ffs+intl", "+", "write", sample_txt, "Readme.txt"])
        big_len = os.path.getsize(big_single)
        alloc_cnt = convert_raw_to_dynamic_vhd(big_single, dyn_single, block_size=524288)
        phys_sz = os.path.getsize(dyn_single)
        print(f"Dynamic VHD allocated {alloc_cnt} blocks ({phys_sz} bytes on disk vs {big_len} virtual)")
        assert phys_sz < big_len // 2

        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:dyn_single.vhd")
        print(out)
        assert "Container    : Dynamic VHD" in out
        assert f"({big_len} bytes)" in out
        assert "Vol: SparseAmiga" in out

        print("[5/6] Creating Dynamic (Sparse) VHD with Multi-Partition RDB...")
        dyn_rdb = os.path.join(tmp_dir, "dyn_rdb.vhd")
        convert_raw_to_dynamic_vhd(rdb_hdf, dyn_rdb, block_size=524288)
        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:dyn_rdb.vhd")
        print(out)
        assert "Container    : Dynamic VHD" in out
        assert "Rigid Disk Block (RDB / RDSK)" in out
        assert "Vol: Workbench31" in out
        assert "Vol: WorkVol" in out

        print("[6/6] Testing Blank / Unformatted Fixed VHD & LIST command...")
        blank_raw = os.path.join(tmp_dir, "blank.hdf")
        blank_vhd = os.path.join(tmp_dir, "blank.vhd")
        with open(blank_raw, "wb") as f:
            f.write(bytes(1024 * 1024))
        convert_raw_to_fixed_vhd(blank_raw, blank_vhd)
        out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:blank.vhd")
        print(out)
        assert "Container    : Fixed VHD" in out
        assert "Raw / Unformatted Image" in out

        out_list = run_vamos_hdfmount(tmp_dir, "LIST")
        print(out_list)
        assert "No HDF or VHD drives are currently assigned." in out_list

        print("[7/7] Testing 68000 Resident hdfmount.device Hunk Loader + Dynamic/Fixed VHD Read/Write...")
        before_dyn_sz = os.path.getsize(dyn_single)
        drv_cmd = [
            VAMOS,
            "-q",
            "-V", f"work:{PROJECT_DIR}",
            "-V", f"imgs:{tmp_dir}",
            "work:build/test_driver_io",
            "imgs:dyn_single.vhd",
            "imgs:fixed.vhd",
        ]
        drv_out = run_cmd(drv_cmd, cwd="/tmp")
        print(drv_out)
        assert "ALL 68000 DRIVER I/O TESTS PASSED!" in drv_out

        # Host-side verification of the Dynamic VHD modified by 68000 hdfmount.device!
        after_dyn_sz = os.path.getsize(dyn_single)
        assert after_dyn_sz == before_dyn_sz + 512 + 524288, (
            f"Expected Dynamic VHD to grow by 1 block (524800 B), got {after_dyn_sz - before_dyn_sz}"
        )
        with open(dyn_single, "rb") as f:
            vhd_bytes = f.read()
        # Verify trailing 512-byte conectix footer and checksum at new EOF!
        tail_ftr = bytearray(vhd_bytes[-512:])
        assert tail_ftr[0:8] == b"conectix"
        got_ck = struct.unpack_from(">I", tail_ftr, 0x40)[0]
        assert got_ck == vhd_checksum(tail_ftr, 0x40), "Dynamic VHD trailing footer checksum invalid!"
        # Verify BAT[3] points to the newly allocated block and sectors 2..3 have our data & bitmap bits
        bat3_sec = struct.unpack_from(">I", vhd_bytes, 1536 + 3 * 4)[0]
        assert bat3_sec != 0xFFFFFFFF
        blk3_off = bat3_sec * 512
        # Sector bitmap bits 2 and 3 (0x30 in byte 0: bit7=sec0, bit6=sec1, bit5=sec2, bit4=sec3)
        assert vhd_bytes[blk3_off] == 0x30, f"Unexpected sector bitmap byte 0: 0x{vhd_bytes[blk3_off]:02X}"
        written_payload = vhd_bytes[blk3_off + 512 + 1024 : blk3_off + 512 + 2048]
        assert written_payload[:30] == b"AMIGA_DYN_VHD_SPARSE_WRITE_OK!"
        # Also re-inspect the modified Dynamic VHD with 68000 HDFMount INFO to ensure FS volume is still valid!
        re_out = run_vamos_hdfmount(tmp_dir, "INFO", "imgs:dyn_single.vhd")
        assert "Vol: SparseAmiga" in re_out
        print("OK: Host-side & 68000 re-inspection of modified Dynamic VHD passed 100%!")

        print("\nALL 7 VAMOS 68000 TESTS PASSED!")
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
