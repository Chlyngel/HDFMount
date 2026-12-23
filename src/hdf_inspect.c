/*
 * hdf_inspect.c - Auto-detects:
 *   - Container formats: Flat HDF/ADF, Microsoft Fixed VHD, Microsoft Dynamic (Sparse) VHD
 *   - Partitioning & Filesystems: Rigid Disk Block (RDSK), Single-Partition OFS/FFS/SFS/PFS3,
 *     ADF floppy images, and raw/unformatted images
 *   - RootBlock checksum verification, Volume Name extraction, and embedded RDB FSHD/LSEG loading
 */

#include "hdf_inspect.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include <exec/types.h>
#include <exec/memory.h>
#include <devices/hardblocks.h>
#include <dos/dos.h>
#include <dos/filehandler.h>
#include <proto/exec.h>
#include <proto/dos.h>

#ifndef T_SHORT
#define T_SHORT         2UL
#endif
#ifndef ST_ROOT
#define ST_ROOT         1UL
#endif

#define VHD_DISK_FIXED  2UL
#define VHD_DISK_DYN    3UL
#define VHD_DISK_DIFF   4UL

static ULONG get_be32(const UBYTE *p) {
    return (((ULONG)p[0]) << 24) |
           (((ULONG)p[1]) << 16) |
           (((ULONG)p[2]) << 8) |
           ((ULONG)p[3]);
}

static UWORD get_be16(const UBYTE *p) {
    return (UWORD)((((UWORD)p[0]) << 8) | ((UWORD)p[1]));
}

static ULONG checksum_longs(const UBYTE *buf, ULONG num_longs) {
    ULONG sum = 0;
    ULONG i;
    for (i = 0; i < num_longs; i++) {
        sum += get_be32(buf + i * 4);
    }
    return sum;
}

static void trim_padded_ascii(char *dst, unsigned int dst_sz, const char *src, unsigned int src_len) {
    unsigned int n = (src_len < dst_sz - 1) ? src_len : (dst_sz - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t' || dst[n - 1] == '\r' || dst[n - 1] == '\n')) {
        dst[--n] = '\0';
    }
}

static void copy_bstr_field(char *dst, unsigned int dst_sz, const UBYTE *bstr, unsigned int max_chars) {
    unsigned int len = bstr[0];
    unsigned int i, out = 0;
    if (len > max_chars) len = max_chars;
    if (len >= dst_sz) len = dst_sz - 1;
    for (i = 0; i < len; i++) {
        UBYTE c = bstr[1 + i];
        if (c >= 32 && c != 127) {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

static int is_dos_ofs_ffs(ULONG dt) {
    return ((dt & 0xFFFFFF00UL) == 0x444F5300UL) && ((dt & 0xFFUL) <= 7UL);
}

static int is_known_thirdparty_fs(ULONG dt) {
    ULONG hi3 = dt & 0xFFFFFF00UL;
    if (hi3 == 0x53465300UL) return 1; /* SFS\0, SFS\2 */
    if (hi3 == 0x50465300UL) return 1; /* PFS\0..PFS\3 */
    if (hi3 == 0x50445300UL) return 1; /* PDS\0..PDS\3 */
    if (dt  == 0x6D754653UL) return 1; /* muFS */
    if (hi3 == 0x4D534400UL) return 1; /* MSD\0 */
    if (hi3 == 0x46415400UL) return 1; /* FAT95 */
    return 0;
}

const char *hdf_container_label(UBYTE container_type) {
    switch (container_type) {
        case HDF_CONT_VHD_FIXED:   return "Fixed VHD";
        case HDF_CONT_VHD_DYNAMIC: return "Dynamic VHD";
        default:                   return "HDF";
    }
}

void hdf_format_dostype(ULONG dt, char *buf, unsigned int buf_size) {
    char c0 = (char)((dt >> 24) & 0xFF);
    char c1 = (char)((dt >> 16) & 0xFF);
    char c2 = (char)((dt >> 8) & 0xFF);
    unsigned int lo = (unsigned int)(dt & 0xFF);

    if (is_dos_ofs_ffs(dt)) {
        static const char * const names[8] = {
            "OFS", "FFS", "OFS Intl", "FFS Intl",
            "OFS DirCache", "FFS DirCache", "OFS LNFS", "FFS LNFS"
        };
        snprintf(buf, buf_size, "DOS\\%u (%s)", lo, names[lo]);
        return;
    }

    if (isprint((unsigned char)c0) && isprint((unsigned char)c1) && isprint((unsigned char)c2)) {
        if (lo < 10) {
            snprintf(buf, buf_size, "%c%c%c\\%u", c0, c1, c2, lo);
        } else if (isprint((unsigned char)lo)) {
            snprintf(buf, buf_size, "%c%c%c%c", c0, c1, c2, (char)lo);
        } else {
            snprintf(buf, buf_size, "0x%08lX", (unsigned long)dt);
        }
    } else {
        snprintf(buf, buf_size, "0x%08lX", (unsigned long)dt);
    }
}

void hdf_format_size(ULONG bytes, char *buf, unsigned int buf_size) {
    if (bytes >= 1024UL * 1024UL) {
        ULONG mb_tenths = (bytes / 1024UL) * 10UL / 1024UL;
        snprintf(buf, buf_size, "%lu.%lu MB",
                 (unsigned long)(mb_tenths / 10UL),
                 (unsigned long)(mb_tenths % 10UL));
    } else if (bytes >= 1024UL) {
        snprintf(buf, buf_size, "%lu KB", (unsigned long)((bytes + 512UL) / 1024UL));
    } else {
        snprintf(buf, buf_size, "%lu B", (unsigned long)bytes);
    }
}

static int seek_file_u32(BPTR fh, ULONG byte_offset) {
    if (byte_offset <= 0x7FFFFFFFUL) {
        return Seek(fh, (LONG)byte_offset, OFFSET_BEGINNING) >= 0;
    }
    if (Seek(fh, 0, OFFSET_BEGINNING) < 0) return 0;
    while (byte_offset > 0) {
        LONG step = (byte_offset > 0x40000000UL) ? 0x40000000L : (LONG)byte_offset;
        if (Seek(fh, step, OFFSET_CURRENT) < 0) return 0;
        byte_offset -= (ULONG)step;
    }
    return 1;
}

/* Unified virtual image stream over Raw HDF, Fixed VHD, or Dynamic VHD */
typedef struct {
    BPTR   fh;
    ULONG  file_size;
    ULONG  virtual_size;
    ULONG  virtual_sec512;
    UBYTE  container_type;
    ULONG  vhd_bat_offset;
    ULONG  vhd_max_bat;
    ULONG  vhd_block_size;
    ULONG  vhd_sec_per_blk;
    ULONG  vhd_bmap_bytes;
    ULONG *vhd_bat;
    UBYTE *vhd_bmap;
    ULONG  vhd_cached_blk;
} VirtualImageStream;

static void close_virtual_stream(VirtualImageStream *st) {
    if (st->vhd_bat && st->vhd_max_bat) {
        FreeMem(st->vhd_bat, st->vhd_max_bat * 4UL);
        st->vhd_bat = NULL;
    }
    if (st->vhd_bmap && st->vhd_bmap_bytes) {
        FreeMem(st->vhd_bmap, st->vhd_bmap_bytes);
        st->vhd_bmap = NULL;
    }
}

static int is_valid_vhd_footer(const UBYTE *ftr, ULONG *out_disk_type,
                               ULONG *out_size_hi, ULONG *out_size_lo,
                               ULONG *out_data_hi, ULONG *out_data_lo,
                               UWORD *out_cyls, UBYTE *out_heads, UBYTE *out_secs) {
    ULONG fmt_ver, disk_type, sz_hi, sz_lo;
    if (memcmp(ftr, "conectix", 8) != 0) return 0;
    fmt_ver   = get_be32(ftr + 0x0C);
    disk_type = get_be32(ftr + 0x3C);
    if ((fmt_ver & 0xFFFF0000UL) != 0x00010000UL) return 0;
    if (disk_type != VHD_DISK_FIXED && disk_type != VHD_DISK_DYN && disk_type != VHD_DISK_DIFF) return 0;

    sz_hi = get_be32(ftr + 0x30);
    sz_lo = get_be32(ftr + 0x34);
    if (sz_hi == 0 && sz_lo < 512UL) return 0;

    if (out_disk_type) *out_disk_type = disk_type;
    if (out_size_hi)   *out_size_hi   = sz_hi;
    if (out_size_lo)   *out_size_lo   = sz_lo;
    if (out_data_hi)   *out_data_hi   = get_be32(ftr + 0x10);
    if (out_data_lo)   *out_data_lo   = get_be32(ftr + 0x14);
    if (out_cyls)      *out_cyls      = get_be16(ftr + 0x38);
    if (out_heads)     *out_heads     = ftr[0x3A];
    if (out_secs)      *out_secs      = ftr[0x3B];
    return 1;
}

static int init_virtual_stream(BPTR fh, ULONG file_size, VirtualImageStream *st,
                               HDFImageInfo *info, char *err_buf, unsigned int err_size) {
    UBYTE ftr[512];
    UBYTE dyn[64];
    ULONG disk_type = 0, sz_hi = 0, sz_lo = 0, data_hi = 0, data_lo = 0;
    UWORD v_cyls = 0;
    UBYTE v_heads = 0, v_secs = 0;
    int has_header_ftr = 0;
    int has_tail_ftr   = 0;

    memset(st, 0, sizeof(*st));
    st->fh             = fh;
    st->file_size      = file_size;
    st->virtual_size   = file_size;
    st->virtual_sec512 = file_size >> 9;
    st->container_type = HDF_CONT_RAW;
    st->vhd_cached_blk = 0xFFFFFFFFUL;

    /* 1. Check offset 0 for Dynamic/Differencing VHD header-copy of "conectix" footer */
    if (file_size >= 1536UL && seek_file_u32(fh, 0) && Read(fh, ftr, 512) == 512) {
        if (is_valid_vhd_footer(ftr, &disk_type, &sz_hi, &sz_lo, &data_hi, &data_lo,
                                &v_cyls, &v_heads, &v_secs) &&
            (disk_type == VHD_DISK_DYN || disk_type == VHD_DISK_DIFF)) {
            has_header_ftr = 1;
        }
    }

    /* 2. Otherwise check last 512 (or legacy 511) bytes for Fixed/Dynamic VHD footer */
    if (!has_header_ftr && file_size >= 1024UL) {
        if (seek_file_u32(fh, file_size - 512UL) && Read(fh, ftr, 512) == 512) {
            if (is_valid_vhd_footer(ftr, &disk_type, &sz_hi, &sz_lo, &data_hi, &data_lo,
                                    &v_cyls, &v_heads, &v_secs)) {
                has_tail_ftr = 1;
            }
        }
        if (!has_tail_ftr && seek_file_u32(fh, file_size - 511UL) && Read(fh, ftr, 511) == 511) {
            ftr[511] = 0;
            if (is_valid_vhd_footer(ftr, &disk_type, &sz_hi, &sz_lo, &data_hi, &data_lo,
                                    &v_cyls, &v_heads, &v_secs)) {
                has_tail_ftr = 1;
            }
        }
    }

    if (!has_header_ftr && !has_tail_ftr) {
        /* Plain HDF / RDB / ADF file */
        info->container_type = HDF_CONT_RAW;
        info->virtual_size   = file_size;
        info->virtual_sec512 = file_size >> 9;
        return 1;
    }

    if (disk_type == VHD_DISK_DIFF) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size,
                     "Differencing VHD is not standalone (merge to Fixed or Dynamic VHD first)");
        }
        return 0;
    }

    if (sz_hi >= 0x200UL) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "VHD virtual size exceeds 2 TB limit");
        return 0;
    }

    info->vhd_chs_cyls  = v_cyls;
    info->vhd_chs_heads = v_heads;
    info->vhd_chs_secs  = v_secs;

    if (disk_type == VHD_DISK_FIXED) {
        ULONG virt = (sz_hi == 0 && sz_lo <= file_size - 511UL) ? sz_lo : (file_size - 512UL);
        st->container_type   = HDF_CONT_VHD_FIXED;
        st->virtual_size     = virt;
        st->virtual_sec512   = virt >> 9;
        info->container_type = HDF_CONT_VHD_FIXED;
        info->virtual_size   = virt;
        info->virtual_sec512 = virt >> 9;
        return 1;
    }

    /* Dynamic VHD (Disk Type 3): read Dynamic Disk Header ("cxsparse") and BAT */
    if (data_hi != 0 || data_lo + 64UL > file_size) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Corrupt Dynamic VHD data offset");
        return 0;
    }

    if (!seek_file_u32(fh, data_lo) || Read(fh, dyn, 64) != 64 || memcmp(dyn, "cxsparse", 8) != 0) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Missing 'cxsparse' header in Dynamic VHD");
        return 0;
    }

    {
        ULONG bat_hi   = get_be32(dyn + 0x10);
        ULONG bat_lo   = get_be32(dyn + 0x14);
        ULONG max_bat  = get_be32(dyn + 0x1C);
        ULONG blk_size = get_be32(dyn + 0x20);
        ULONG bat_bytes;

        if (bat_hi != 0 || max_bat == 0 || max_bat > 262144UL ||
            blk_size < 512UL || (blk_size & (blk_size - 1UL)) != 0) {
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Unsupported Dynamic VHD BAT geometry");
            return 0;
        }

        bat_bytes = max_bat * 4UL;
        if (bat_lo > file_size || bat_bytes > (file_size - bat_lo)) {
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Truncated Dynamic VHD BAT table");
            return 0;
        }

        st->container_type  = HDF_CONT_VHD_DYNAMIC;
        st->virtual_sec512  = (sz_lo >> 9) | (sz_hi << 23);
        st->virtual_size    = (sz_hi == 0) ? sz_lo : 0xFFFFFE00UL;
        st->vhd_bat_offset  = bat_lo;
        st->vhd_max_bat     = max_bat;
        st->vhd_block_size  = blk_size;
        st->vhd_sec_per_blk = blk_size >> 9;
        st->vhd_bmap_bytes  = (((st->vhd_sec_per_blk + 7UL) >> 3) + 511UL) & ~511UL;

        st->vhd_bat  = (ULONG *)AllocMem(bat_bytes, MEMF_ANY);
        st->vhd_bmap = (UBYTE *)AllocMem(st->vhd_bmap_bytes, MEMF_ANY);
        if (!st->vhd_bat || !st->vhd_bmap) {
            close_virtual_stream(st);
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Out of memory reading VHD BAT");
            return 0;
        }

        if (!seek_file_u32(fh, bat_lo) || Read(fh, st->vhd_bat, (LONG)bat_bytes) != (LONG)bat_bytes) {
            close_virtual_stream(st);
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Failed reading Dynamic VHD BAT");
            return 0;
        }

        info->container_type = HDF_CONT_VHD_DYNAMIC;
        info->virtual_size   = st->virtual_size;
        info->virtual_sec512 = st->virtual_sec512;
        info->vhd_bat_offset = bat_lo;
        info->vhd_max_bat    = max_bat;
        info->vhd_block_size = blk_size;
    }

    return 1;
}

static int stream_read(VirtualImageStream *st, ULONG virt_off, UBYTE *dst, ULONG len) {
    ULONG done = 0;
    UBYTE sec_buf[512];

    if (virt_off > st->virtual_size || len > (st->virtual_size - virt_off)) {
        return 0;
    }

    if (st->container_type != HDF_CONT_VHD_DYNAMIC) {
        return seek_file_u32(st->fh, virt_off) && Read(st->fh, dst, (LONG)len) == (LONG)len;
    }

    while (done < len) {
        ULONG cur_off    = virt_off + done;
        ULONG lba        = cur_off >> 9;
        ULONG sub_off    = cur_off & 511UL;
        ULONG chunk      = 512UL - sub_off;
        ULONG blk_idx    = lba / st->vhd_sec_per_blk;
        ULONG sec_in_blk = lba % st->vhd_sec_per_blk;
        ULONG bat_sec;

        if (chunk > (len - done)) chunk = len - done;
        if (blk_idx >= st->vhd_max_bat) return 0;

        bat_sec = st->vhd_bat[blk_idx];
        if (bat_sec == 0xFFFFFFFFUL) {
            memset(dst + done, 0, chunk);
        } else {
            if (bat_sec >= 0x00800000UL) return 0;
            if (st->vhd_cached_blk != blk_idx) {
                if (!seek_file_u32(st->fh, bat_sec << 9) ||
                    Read(st->fh, st->vhd_bmap, (LONG)st->vhd_bmap_bytes) != (LONG)st->vhd_bmap_bytes) {
                    return 0;
                }
                st->vhd_cached_blk = blk_idx;
            }
            if (!(st->vhd_bmap[sec_in_blk >> 3] & (UBYTE)(0x80U >> (sec_in_blk & 7U)))) {
                memset(dst + done, 0, chunk);
            } else {
                ULONG phys_off = (bat_sec << 9) + st->vhd_bmap_bytes + (sec_in_blk << 9);
                if (sub_off == 0 && chunk == 512UL) {
                    if (!seek_file_u32(st->fh, phys_off) || Read(st->fh, dst + done, 512) != 512) return 0;
                } else {
                    if (!seek_file_u32(st->fh, phys_off) || Read(st->fh, sec_buf, 512) != 512) return 0;
                    memcpy(dst + done, sec_buf + sub_off, chunk);
                }
            }
        }
        done += chunk;
    }

    return 1;
}

static int probe_root_block(VirtualImageStream *st, ULONG byte_offset, ULONG block_size,
                            char *vol_out, unsigned int vol_sz) {
    UBYTE *blk;
    ULONG nlongs = block_size / 4;
    int valid = 0;

    if (block_size < 512 || block_size > 16384) return 0;
    if (byte_offset > st->virtual_size || block_size > (st->virtual_size - byte_offset)) return 0;

    blk = (UBYTE *)AllocMem(block_size, MEMF_ANY);
    if (!blk) return 0;

    if (stream_read(st, byte_offset, blk, block_size)) {
        ULONG type_id = get_be32(blk);
        ULONG sub_id  = get_be32(blk + block_size - 4);
        ULONG ht_size = get_be32(blk + 12);

        if (type_id == T_SHORT && sub_id == ST_ROOT &&
            ht_size >= 6 && ht_size <= (nlongs - 50) &&
            checksum_longs(blk, nlongs) == 0) {
            valid = 1;
            if (vol_out && vol_sz > 0) {
                copy_bstr_field(vol_out, vol_sz, blk + block_size - 80, 30);
            }
        }
    }

    FreeMem(blk, block_size);
    return valid;
}

static void factor_exact_geometry(ULONG total_blocks, ULONG *out_cyls, ULONG *out_heads, ULONG *out_secs) {
    static const ULONG pref_secs[] = { 32, 63, 22, 16, 11, 64, 36, 18, 17, 8, 4, 2, 1 };
    unsigned int i;
    ULONG secs = 1, cyls, heads = 1;

    if (total_blocks == 1760) {
        *out_cyls = 80; *out_heads = 2; *out_secs = 11;
        return;
    }
    if (total_blocks == 3520) {
        *out_cyls = 80; *out_heads = 2; *out_secs = 22;
        return;
    }

    for (i = 0; i < sizeof(pref_secs) / sizeof(pref_secs[0]); i++) {
        if (total_blocks % pref_secs[i] == 0) {
            secs = pref_secs[i];
            break;
        }
    }

    cyls = total_blocks / secs;
    while (cyls > 65535UL) {
        ULONG d;
        int factored = 0;
        for (d = 2; d <= 16; d++) {
            if (cyls % d == 0 && heads * d <= 256UL) {
                cyls  /= d;
                heads *= d;
                factored = 1;
                break;
            }
        }
        if (!factored) break;
    }

    *out_cyls  = cyls;
    *out_heads = heads;
    *out_secs  = secs;
}

static int try_inspect_rdb(VirtualImageStream *st, HDFImageInfo *info) {
    static const ULONG strides[] = { 512, 1024, 2048, 4096 };
    UBYTE *buf;
    unsigned int s_idx;
    ULONG blk_idx;
    int found_rdb = 0;
    ULONG rdb_offset = 0;
    ULONG rdb_block_bytes = 512;
    ULONG part_blk, fs_blk;

    buf = (UBYTE *)AllocMem(4096, MEMF_ANY);
    if (!buf) return 0;

    for (s_idx = 0; s_idx < 4 && !found_rdb; s_idx++) {
        ULONG stride = strides[s_idx];
        for (blk_idx = 0; blk_idx < RDB_LOCATION_LIMIT; blk_idx++) {
            ULONG off = blk_idx * stride;
            if (off + stride > st->virtual_size) break;
            if (!stream_read(st, off, buf, stride)) break;

            if (get_be32(buf) == IDNAME_RIGIDDISK) {
                ULONG summed = get_be32(buf + 4);
                if (summed >= 16 && summed <= (stride / 4) && checksum_longs(buf, summed) == 0) {
                    found_rdb = 1;
                    rdb_offset = off;
                    rdb_block_bytes = get_be32(buf + 16);
                    if (rdb_block_bytes < 512 || rdb_block_bytes > 4096 || (rdb_block_bytes & 511)) {
                        rdb_block_bytes = stride;
                    }
                    break;
                }
            }
        }
    }

    if (!found_rdb) {
        FreeMem(buf, 4096);
        return 0;
    }

    if (!stream_read(st, rdb_offset, buf, rdb_block_bytes)) {
        FreeMem(buf, 4096);
        return 0;
    }

    {
        const struct RigidDiskBlock *rdb = (const struct RigidDiskBlock *)buf;
        ULONG total_phys_blocks = st->virtual_size / rdb_block_bytes;

        info->format           = HDF_FMT_RDB;
        info->dev_block_size   = rdb_block_bytes;
        info->dev_total_blocks = total_phys_blocks;
        info->dev_heads        = rdb->rdb_Heads ? rdb->rdb_Heads : 1;
        info->dev_sectors      = rdb->rdb_Sectors ? rdb->rdb_Sectors : 32;
        info->dev_cylinders    = rdb->rdb_Cylinders ? rdb->rdb_Cylinders :
                                 (total_phys_blocks / (info->dev_heads * info->dev_sectors));
        if (info->dev_cylinders == 0) info->dev_cylinders = 1;

        trim_padded_ascii(info->rdb_vendor,  sizeof(info->rdb_vendor),  rdb->rdb_DiskVendor,  8);
        trim_padded_ascii(info->rdb_product, sizeof(info->rdb_product), rdb->rdb_DiskProduct, 16);

        part_blk = rdb->rdb_PartitionList;
        fs_blk   = rdb->rdb_FileSysHeaderList;
        info->has_custom_fs = (fs_blk != 0xFFFFFFFFUL) ? 1 : 0;
    }

    info->num_parts = 0;
    while (part_blk != 0xFFFFFFFFUL && info->num_parts < MAX_RDB_PARTITIONS) {
        ULONG off = part_blk * rdb_block_bytes;
        const struct PartitionBlock *pb;
        const ULONG *env;
        ULONG summed, tbl_sz;
        HDFPartInfo *pi;
        ULONG base_blk_bytes, num_cyls, logical_blocks, part_start_byte;

        if (off > st->virtual_size || rdb_block_bytes > (st->virtual_size - off)) break;
        if (!stream_read(st, off, buf, rdb_block_bytes)) break;

        if (get_be32(buf) != IDNAME_PARTITION) break;
        summed = get_be32(buf + 4);
        if (summed < 16 || summed > (rdb_block_bytes / 4) || checksum_longs(buf, summed) != 0) break;

        pb     = (const struct PartitionBlock *)buf;
        env    = pb->pb_Environment;
        tbl_sz = env[DE_TABLESIZE];

        pi = &info->parts[info->num_parts];
        memset(pi, 0, sizeof(*pi));

        copy_bstr_field(pi->drive_name, sizeof(pi->drive_name), pb->pb_DriveName, 30);
        if (pi->drive_name[0] == '\0') {
            snprintf(pi->drive_name, sizeof(pi->drive_name), "HDF%u", (unsigned int)info->num_parts);
        }

        base_blk_bytes       = (env[DE_SIZEBLOCK] ? env[DE_SIZEBLOCK] : 128UL) * 4UL;
        pi->phys_block_size  = base_blk_bytes;
        pi->secs_per_block   = (tbl_sz >= DE_SECSPERBLK && env[DE_SECSPERBLK] > 0) ? env[DE_SECSPERBLK] : 1UL;
        pi->block_size       = base_blk_bytes * pi->secs_per_block;
        pi->surfaces         = env[DE_NUMHEADS] ? env[DE_NUMHEADS] : 1UL;
        pi->blocks_per_track = env[DE_BLKSPERTRACK] ? env[DE_BLKSPERTRACK] : 32UL;
        pi->reserved         = (tbl_sz >= DE_RESERVEDBLKS) ? env[DE_RESERVEDBLKS] : 2UL;
        pi->prealloc         = (tbl_sz >= DE_PREFAC) ? env[DE_PREFAC] : 0UL;
        pi->interleave       = (tbl_sz >= DE_INTERLEAVE) ? env[DE_INTERLEAVE] : 0UL;
        pi->low_cyl          = (tbl_sz >= DE_LOWCYL) ? env[DE_LOWCYL] : 0UL;
        pi->high_cyl         = (tbl_sz >= DE_UPPERCYL) ? env[DE_UPPERCYL] : 0UL;
        pi->num_buffers      = (tbl_sz >= DE_NUMBUFFERS && env[DE_NUMBUFFERS] >= 5) ? env[DE_NUMBUFFERS] : 30UL;
        pi->buf_mem_type     = (tbl_sz >= DE_BUFMEMTYPE && env[DE_BUFMEMTYPE] != 0) ? env[DE_BUFMEMTYPE] : MEMF_PUBLIC;
        pi->max_transfer     = (tbl_sz >= DE_MAXTRANSFER && env[DE_MAXTRANSFER] != 0) ? env[DE_MAXTRANSFER] : 0x00FFFFFFUL;
        pi->mask             = (tbl_sz >= DE_MASK && env[DE_MASK] != 0) ? env[DE_MASK] : 0xFFFFFFFEUL;
        pi->boot_pri         = (tbl_sz >= DE_BOOTPRI) ? (LONG)env[DE_BOOTPRI] : 0;
        pi->dos_type         = (tbl_sz >= DE_DOSTYPE && env[DE_DOSTYPE] != 0) ? env[DE_DOSTYPE] : 0x444F5301UL;
        pi->bootable         = (pb->pb_Flags & PBFF_BOOTABLE) ? 1 : 0;
        pi->nomount          = (pb->pb_Flags & PBFF_NOMOUNT) ? 1 : 0;

        part_blk = pb->pb_Next;

        num_cyls        = (pi->high_cyl >= pi->low_cyl) ? (pi->high_cyl - pi->low_cyl + 1UL) : 0UL;
        logical_blocks  = (num_cyls * pi->surfaces * pi->blocks_per_track) / pi->secs_per_block;
        pi->size_bytes  = logical_blocks * pi->block_size;
        part_start_byte = pi->low_cyl * pi->surfaces * pi->blocks_per_track * base_blk_bytes;

        if (is_dos_ofs_ffs(pi->dos_type) && logical_blocks > pi->reserved) {
            ULONG root_blk = (pi->reserved + logical_blocks - 1UL) / 2UL;
            ULONG root_off = part_start_byte + root_blk * pi->block_size;
            if (probe_root_block(st, root_off, pi->block_size,
                                 pi->volume_name, sizeof(pi->volume_name))) {
                pi->root_valid      = 1;
                pi->has_volume_name = (pi->volume_name[0] != '\0') ? 1 : 0;
            }
        }

        info->num_parts++;
    }

    FreeMem(buf, 4096);
    return info->num_parts > 0;
}

typedef struct {
    ULONG cyls;
    ULONG heads;
    ULONG secs;
    ULONG reserved;
} GeoCandidate;

static void add_candidate(GeoCandidate *list, int *count, int max_c,
                          ULONG cyls, ULONG heads, ULONG secs, ULONG reserved) {
    int i;
    if (cyls == 0 || heads == 0 || secs == 0 || *count >= max_c) return;
    for (i = 0; i < *count; i++) {
        if (list[i].cyls == cyls && list[i].heads == heads &&
            list[i].secs == secs && list[i].reserved == reserved) {
            return;
        }
    }
    list[*count].cyls     = cyls;
    list[*count].heads    = heads;
    list[*count].secs     = secs;
    list[*count].reserved = reserved;
    (*count)++;
}

static void inspect_single_or_raw(VirtualImageStream *st, HDFImageInfo *info) {
    static const ULONG block_sizes[] = { 512, 1024, 2048, 4096 };
    UBYTE hdr[16];
    ULONG boot_magic = 0;
    ULONG virt_size  = st->virtual_size;
    HDFPartInfo *pi  = &info->parts[0];
    unsigned int b_idx;

    memset(hdr, 0, sizeof(hdr));
    if (stream_read(st, 0, hdr, sizeof(hdr))) {
        boot_magic = get_be32(hdr);
    }

    memset(pi, 0, sizeof(*pi));
    snprintf(pi->drive_name, sizeof(pi->drive_name), "HDF0");
    pi->secs_per_block = 1;
    pi->reserved       = 2;
    pi->prealloc       = 0;
    pi->interleave     = 0;
    pi->low_cyl        = 0;
    pi->num_buffers    = 30;
    pi->buf_mem_type   = MEMF_PUBLIC;
    pi->max_transfer   = 0x00FFFFFFUL;
    pi->mask           = 0xFFFFFFFEUL;
    pi->boot_pri       = 0;

    if (is_dos_ofs_ffs(boot_magic)) {
        for (b_idx = 0; b_idx < 4; b_idx++) {
            ULONG bs = block_sizes[b_idx];
            ULONG raw_blocks = virt_size / bs;
            GeoCandidate cands[14];
            int ncand = 0, c;
            ULONG ec, eh, es, h2, c2, h1, c1;

            if (raw_blocks < 4) continue;

            if (bs == 512 && raw_blocks == 1760) add_candidate(cands, &ncand, 14, 80, 2, 11, 2);
            if (bs == 512 && raw_blocks == 3520) add_candidate(cands, &ncand, 14, 80, 2, 22, 2);

            /* VHD Footer CHS geometry candidate if this is a VHD */
            if (bs == 512 && info->vhd_chs_cyls && info->vhd_chs_heads && info->vhd_chs_secs) {
                ULONG vblks = (ULONG)info->vhd_chs_cyls * (ULONG)info->vhd_chs_heads * (ULONG)info->vhd_chs_secs;
                if (vblks <= raw_blocks) {
                    add_candidate(cands, &ncand, 14, info->vhd_chs_cyls, info->vhd_chs_heads, info->vhd_chs_secs, 2);
                }
            }

            /* WinUAE / amitools Algo 2 (secs=32, heads=1..256) */
            h2 = 1;
            c2 = raw_blocks / 32UL;
            while (c2 > 65535UL) {
                c2 /= 2UL;
                h2 *= 2UL;
            }
            if (c2 > 0) add_candidate(cands, &ncand, 14, c2, h2, 32, 2);

            /* Exact divisor factorization */
            factor_exact_geometry(raw_blocks, &ec, &eh, &es);
            add_candidate(cands, &ncand, 14, ec, eh, es, 2);

            /* amitools Algo 1 (secs=63, heads=16..128) */
            if (virt_size <= 504UL * 1024UL * 1024UL) h1 = 16;
            else if (virt_size <= 1008UL * 1024UL * 1024UL) h1 = 32;
            else if (virt_size <= 2016UL * 1024UL * 1024UL) h1 = 64;
            else h1 = 128;
            c1 = raw_blocks / (63UL * h1);
            if (c1 > 0) add_candidate(cands, &ncand, 14, c1, h1, 63, 2);

            add_candidate(cands, &ncand, 14, ec, eh, es, 1);

            for (c = 0; c < ncand; c++) {
                ULONG nblks = cands[c].cyls * cands[c].heads * cands[c].secs;
                if (nblks <= cands[c].reserved) continue;
                {
                    ULONG root_blk = (cands[c].reserved + nblks - 1UL) / 2UL;
                    if (probe_root_block(st, root_blk * bs, bs,
                                         pi->volume_name, sizeof(pi->volume_name))) {
                        info->format           = HDF_FMT_SINGLE;
                        info->num_parts        = 1;
                        info->dev_block_size   = bs;
                        info->dev_cylinders    = cands[c].cyls;
                        info->dev_heads        = cands[c].heads;
                        info->dev_sectors      = cands[c].secs;
                        info->dev_total_blocks = nblks;

                        pi->block_size         = bs;
                        pi->phys_block_size    = bs;
                        pi->surfaces           = cands[c].heads;
                        pi->blocks_per_track   = cands[c].secs;
                        pi->reserved           = cands[c].reserved;
                        pi->low_cyl            = 0;
                        pi->high_cyl           = cands[c].cyls - 1UL;
                        pi->dos_type           = boot_magic;
                        pi->size_bytes         = nblks * bs;
                        pi->root_valid         = 1;
                        pi->has_volume_name    = (pi->volume_name[0] != '\0') ? 1 : 0;
                        return;
                    }
                }
            }
        }
    }

    /* Known 3rd-party single-partition FS (SFS, PFS3) or unformatted/raw HDF/VHD */
    {
        ULONG bs = 512;
        ULONG raw_blocks = virt_size / bs;
        ULONG cyls, heads, secs;

        factor_exact_geometry(raw_blocks, &cyls, &heads, &secs);

        info->dev_block_size   = bs;
        info->dev_cylinders    = cyls;
        info->dev_heads        = heads;
        info->dev_sectors      = secs;
        info->dev_total_blocks = cyls * heads * secs;
        info->num_parts        = 1;

        pi->block_size         = bs;
        pi->phys_block_size    = bs;
        pi->surfaces           = heads;
        pi->blocks_per_track   = secs;
        pi->reserved           = 2;
        pi->low_cyl            = 0;
        pi->high_cyl           = (cyls > 0) ? (cyls - 1UL) : 0;
        pi->size_bytes         = info->dev_total_blocks * bs;

        if (is_dos_ofs_ffs(boot_magic) || is_known_thirdparty_fs(boot_magic)) {
            info->format = HDF_FMT_SINGLE;
            pi->dos_type = boot_magic;
        } else {
            info->format = HDF_FMT_RAW;
            pi->dos_type = 0x444F5301UL;
        }
    }
}

int hdf_inspect_file(const char *path, HDFImageInfo *out_info, char *err_buf, unsigned int err_size) {
    struct FileInfoBlock *fib = NULL;
    struct InfoData *id       = NULL;
    BPTR lock = 0;
    BPTR fh   = 0;
    VirtualImageStream stream;

    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!path || !*path || !out_info) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "No HDF/VHD file specified");
        return 0;
    }

    memset(out_info, 0, sizeof(*out_info));
    snprintf(out_info->file_path, sizeof(out_info->file_path), "%s", path);

    lock = Lock((STRPTR)path, SHARED_LOCK);
    if (!lock) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Cannot find '%s' (DOS err %ld)", path, (long)IoErr());
        return 0;
    }

    (void)NameFromLock(lock, (STRPTR)out_info->file_path, sizeof(out_info->file_path));

    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    id  = (struct InfoData *)AllocMem(sizeof(struct InfoData), MEMF_PUBLIC | MEMF_CLEAR);
    if (!fib || !id) {
        if (fib) FreeDosObject(DOS_FIB, fib);
        if (id)  FreeMem(id, sizeof(struct InfoData));
        UnLock(lock);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Out of memory");
        return 0;
    }

    if (!Examine(lock, fib)) {
        FreeDosObject(DOS_FIB, fib);
        FreeMem(id, sizeof(struct InfoData));
        UnLock(lock);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Cannot examine '%s'", path);
        return 0;
    }

    if (fib->fib_DirEntryType >= 0) {
        FreeDosObject(DOS_FIB, fib);
        FreeMem(id, sizeof(struct InfoData));
        UnLock(lock);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "'%s' is a drawer, not an HDF/VHD file", path);
        return 0;
    }

    out_info->file_size = (ULONG)fib->fib_Size;
    if (fib->fib_Protection & FIBF_WRITE) {
        out_info->host_read_only = 1;
    }
    if (Info(lock, id) && id->id_DiskState != ID_VALIDATED) {
        out_info->host_read_only = 1;
    }

    FreeDosObject(DOS_FIB, fib);
    FreeMem(id, sizeof(struct InfoData));
    UnLock(lock);

    if (out_info->file_size < 512) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "File is too small (%lu bytes; minimum 512 bytes)",
                     (unsigned long)out_info->file_size);
        }
        return 0;
    }

    fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!fh) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Cannot open '%s' (DOS err %ld)", path, (long)IoErr());
        return 0;
    }

    if (!init_virtual_stream(fh, out_info->file_size, &stream, out_info, err_buf, err_size)) {
        Close(fh);
        return 0;
    }

    if (!try_inspect_rdb(&stream, out_info)) {
        inspect_single_or_raw(&stream, out_info);
    }

    close_virtual_stream(&stream);
    Close(fh);
    return 1;
}

/* Load an embedded RDB filesystem (FSHD -> LSEG chain) from an RDB HDF or VHD */
LONG hdf_load_rdb_filesys(const HDFImageInfo *info, ULONG dos_type, LONG *out_globvec, ULONG *out_stack) {
    BPTR fh;
    UBYTE *buf;
    HDFImageInfo *dummy_info;
    VirtualImageStream st;
    ULONG blk_idx, rdb_block_bytes = 512, fs_blk = 0xFFFFFFFFUL;
    ULONG best_ver = 0, best_lseg = 0xFFFFFFFFUL;
    LONG  best_gv  = -1;
    ULONG best_stk = 8192;
    BPTR  seglist  = 0;

    if (out_globvec) *out_globvec = -1;
    if (out_stack)   *out_stack   = 8192;
    if (!info) return 0;

    fh = Open((STRPTR)info->file_path, MODE_OLDFILE);
    if (!fh) return 0;

    dummy_info = (HDFImageInfo *)AllocMem(sizeof(HDFImageInfo), MEMF_ANY | MEMF_CLEAR);
    if (!dummy_info) {
        Close(fh);
        return 0;
    }
    if (!init_virtual_stream(fh, info->file_size, &st, dummy_info, NULL, 0)) {
        FreeMem(dummy_info, sizeof(HDFImageInfo));
        Close(fh);
        return 0;
    }
    FreeMem(dummy_info, sizeof(HDFImageInfo));

    buf = (UBYTE *)AllocMem(4096, MEMF_ANY);
    if (!buf) {
        close_virtual_stream(&st);
        Close(fh);
        return 0;
    }

    for (blk_idx = 0; blk_idx < RDB_LOCATION_LIMIT; blk_idx++) {
        if (!stream_read(&st, blk_idx * 512UL, buf, 512)) break;
        if (get_be32(buf) == IDNAME_RIGIDDISK) {
            ULONG summed = get_be32(buf + 4);
            if (summed >= 16 && summed <= 128 && checksum_longs(buf, summed) == 0) {
                const struct RigidDiskBlock *rdb = (const struct RigidDiskBlock *)buf;
                rdb_block_bytes = rdb->rdb_BlockBytes ? rdb->rdb_BlockBytes : 512;
                if (rdb_block_bytes < 512 || rdb_block_bytes > 4096) rdb_block_bytes = 512;
                fs_blk = rdb->rdb_FileSysHeaderList;
                break;
            }
        }
    }

    {
        unsigned int guard = 0;
        while (fs_blk != 0xFFFFFFFFUL && guard++ < 32) {
            const struct FileSysHeaderBlock *fhb;
            ULONG summed;
            if (!stream_read(&st, fs_blk * rdb_block_bytes, buf, rdb_block_bytes)) break;
            if (get_be32(buf) != IDNAME_FILESYSHEADER) break;
            summed = get_be32(buf + 4);
            if (summed < 16 || summed > (rdb_block_bytes / 4) || checksum_longs(buf, summed) != 0) break;

            fhb = (const struct FileSysHeaderBlock *)buf;
            if (fhb->fhb_DosType == dos_type && fhb->fhb_SegListBlocks != -1) {
                if (best_lseg == 0xFFFFFFFFUL || fhb->fhb_Version >= best_ver) {
                    best_ver  = fhb->fhb_Version;
                    best_lseg = (ULONG)fhb->fhb_SegListBlocks;
                    best_gv   = fhb->fhb_GlobalVec;
                    if (fhb->fhb_PatchFlags & 0x10UL) {
                        best_stk = fhb->fhb_StackSize;
                    }
                }
            }
            fs_blk = fhb->fhb_Next;
        }
    }

    if (best_lseg != 0xFFFFFFFFUL) {
        const char *tmp_path = "T:hdfm_rdb_fs.seg";
        BPTR out_fh = Open((STRPTR)tmp_path, MODE_NEWFILE);
        if (!out_fh) {
            tmp_path = "RAM:hdfm_rdb_fs.seg";
            out_fh = Open((STRPTR)tmp_path, MODE_NEWFILE);
        }
        if (out_fh) {
            ULONG lblk = best_lseg;
            unsigned int guard = 0;
            int write_ok = 1;

            while (lblk != 0xFFFFFFFFUL && guard++ < 4096) {
                const struct LoadSegBlock *lsb;
                ULONG summed, data_bytes;
                if (!stream_read(&st, lblk * rdb_block_bytes, buf, rdb_block_bytes)) {
                    write_ok = 0;
                    break;
                }
                if (get_be32(buf) != IDNAME_LOADSEG) {
                    write_ok = 0;
                    break;
                }
                summed = get_be32(buf + 4);
                if (summed <= 5 || summed > (rdb_block_bytes / 4) || checksum_longs(buf, summed) != 0) {
                    write_ok = 0;
                    break;
                }
                lsb = (const struct LoadSegBlock *)buf;
                data_bytes = (summed - 5UL) * 4UL;
                if (Write(out_fh, (APTR)lsb->lsb_LoadData, (LONG)data_bytes) != (LONG)data_bytes) {
                    write_ok = 0;
                    break;
                }
                lblk = lsb->lsb_Next;
            }
            Close(out_fh);

            if (write_ok) {
                seglist = LoadSeg((STRPTR)tmp_path);
                if (seglist) {
                    if (out_globvec) *out_globvec = best_gv;
                    if (out_stack && best_stk >= 4096) *out_stack = best_stk;
                }
            }
            (void)DeleteFile((STRPTR)tmp_path);
        }
    }

    FreeMem(buf, 4096);
    close_virtual_stream(&st);
    Close(fh);
    return (LONG)seglist;
}
