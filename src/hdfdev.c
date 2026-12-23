/*
 * hdfdev.c - Self-contained resident Exec block device ("hdfmount.device")
 *
 * Supports:
 *   - Flat HDF / RDB / ADF images
 *   - Microsoft Fixed VHD images (Disk Type 2)
 *   - Microsoft Dynamic / Sparse VHD images (Disk Type 3, full read & write
 *     with on-demand crash-safe sparse block allocation!)
 *
 * Compiled standalone (-nostartfiles -nodefaultlibs -lgcc) into an Amiga Hunk
 * blob that HDFMount loads into MEMF_PUBLIC RAM so mounted drives remain active
 * even after the HDFMount GUI or CLI process exits.
 */

#include "hdfdev.h"

#include <exec/errors.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <devices/trackdisk.h>
#include <devices/newstyle.h>
#include <devices/scsidisk.h>
#include <dos/dostags.h>
#include <utility/tagitem.h>

#include <proto/exec.h>
#include <proto/dos.h>

/* Library bases local to this resident hunk */
struct ExecBase   *SysBase = NULL;
struct DosLibrary *DOSBase = NULL;

static struct HDFDevBase *g_dev_base = NULL;

static const char g_dev_name[]    = HDFDEV_NAME;
static const char g_dev_id[]      = "hdfmount.device " HDFMOUNT_VERSION " (" HDFMOUNT_DATE ")\r\n";
static const char g_server_name[] = HDFDEV_SERVER_NAME;

/* Assembly vector stubs in hdfdev_entry.S */
extern void vec_open(void);
extern void vec_close(void);
extern void vec_expunge(void);
extern void vec_extfunc(void);
extern void vec_beginio(void);
extern void vec_abortio(void);
extern void server_proc_entry(void);

static const APTR g_func_vectors[] = {
    (APTR)vec_open,
    (APTR)vec_close,
    (APTR)vec_expunge,
    (APTR)vec_extfunc,
    (APTR)vec_beginio,
    (APTR)vec_abortio,
    (APTR)-1
};

static const UWORD g_supported_cmds[] = {
    CMD_RESET,
    CMD_READ,
    CMD_WRITE,
    CMD_UPDATE,
    CMD_CLEAR,
    CMD_STOP,
    CMD_START,
    CMD_FLUSH,
    TD_MOTOR,
    TD_SEEK,
    TD_FORMAT,
    TD_REMOVE,
    TD_CHANGENUM,
    TD_CHANGESTATE,
    TD_PROTSTATUS,
    TD_GETDRIVETYPE,
    TD_GETNUMTRACKS,
    TD_ADDCHANGEINT,
    TD_REMCHANGEINT,
    TD_GETGEOMETRY,
    TD_EJECT,
    TD_READ64,
    TD_WRITE64,
    TD_SEEK64,
    TD_FORMAT64,
    ETD_READ,
    ETD_WRITE,
    ETD_MOTOR,
    ETD_SEEK,
    ETD_FORMAT,
    ETD_UPDATE,
    ETD_CLEAR,
    HD_SCSICMD,
    NSCMD_DEVICEQUERY,
    NSCMD_TD_READ64,
    NSCMD_TD_WRITE64,
    NSCMD_TD_SEEK64,
    NSCMD_TD_FORMAT64,
    0
};

/* Minimal freestanding memory/string utilities (zero libc dependency) */
static void dev_memset(void *dst, int val, ULONG len) {
    UBYTE *p = (UBYTE *)dst;
    while (len--) {
        *p++ = (UBYTE)val;
    }
}

static void dev_memcpy(void *dst, const void *src, ULONG len) {
    UBYTE *d = (UBYTE *)dst;
    const UBYTE *s = (const UBYTE *)src;
    while (len--) {
        *d++ = *s++;
    }
}

static void dev_strncpy(char *dst, const char *src, ULONG max_len) {
    ULONG i = 0;
    if (max_len == 0) return;
    while (i + 1 < max_len && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void init_list(struct List *l) {
    l->lh_Head     = (struct Node *)&l->lh_Tail;
    l->lh_Tail     = NULL;
    l->lh_TailPred = (struct Node *)&l->lh_Head;
}

static void init_minlist(struct MinList *l) {
    l->mlh_Head     = (struct MinNode *)&l->mlh_Tail;
    l->mlh_Tail     = NULL;
    l->mlh_TailPred = (struct MinNode *)&l->mlh_Head;
}

static struct HDFUnit *find_unit_locked(struct HDFDevBase *db, ULONG unit_num) {
    struct MinNode *n;
    for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
        if (u->unit_num == unit_num) {
            return u;
        }
    }
    return NULL;
}

static void free_unit_vhd_buffers(struct HDFUnit *u) {
    if (u->vhd_bat && u->vhd_bat_alloc) {
        FreeMem(u->vhd_bat, u->vhd_bat_alloc);
    }
    if (u->vhd_bmap_cache && u->vhd_bmap_bytes) {
        FreeMem(u->vhd_bmap_cache, u->vhd_bmap_bytes);
    }
    u->vhd_bat        = NULL;
    u->vhd_bat_alloc  = 0;
    u->vhd_bmap_cache = NULL;
    u->vhd_bmap_bytes = 0;
    u->vhd_cached_blk = 0xFFFFFFFFUL;
}

static void fire_change_ints(struct HDFUnit *u) {
    struct Node *n;
    Forbid();
    if (u->legacy_rem_int) {
        Cause(u->legacy_rem_int);
    }
    for (n = u->change_ints.lh_Head; n->ln_Succ != NULL; n = n->ln_Succ) {
        struct IOStdReq *req = (struct IOStdReq *)n;
        if (req->io_Data) {
            Cause((struct Interrupt *)req->io_Data);
        }
    }
    Permit();
}

static int ranges_overlap(ULONG a_lo, ULONG a_hi, ULONG b_lo, ULONG b_hi) {
    if (a_hi != 0 && a_hi <= b_lo) return 0;
    if (b_hi != 0 && b_hi <= a_lo) return 0;
    return 1;
}

static BYTE seek_to_u32(struct HDFUnit *u, ULONG target) {
    if (!u->fh) return TDERR_DiskChanged;

    if (!u->pos_valid) {
        if (Seek(u->fh, 0, OFFSET_BEGINNING) < 0) {
            return TDERR_SeekError;
        }
        u->cur_pos   = 0;
        u->pos_valid = 1;
    }

    if (u->cur_pos == target) {
        return 0;
    }

    if (target <= 0x7FFFFFFFUL && u->cur_pos <= 0x7FFFFFFFUL) {
        if (Seek(u->fh, (LONG)target, OFFSET_BEGINNING) < 0) {
            u->pos_valid = 0;
            return TDERR_SeekError;
        }
        u->cur_pos = target;
        return 0;
    }

    while (u->cur_pos != target) {
        if (target > u->cur_pos) {
            ULONG diff = target - u->cur_pos;
            LONG  step = (diff > 0x40000000UL) ? 0x40000000L : (LONG)diff;
            if (Seek(u->fh, step, OFFSET_CURRENT) < 0) {
                u->pos_valid = 0;
                return TDERR_SeekError;
            }
            u->cur_pos += (ULONG)step;
        } else {
            ULONG diff = u->cur_pos - target;
            LONG  step = (diff > 0x40000000UL) ? 0x40000000L : (LONG)diff;
            if (Seek(u->fh, -step, OFFSET_CURRENT) < 0) {
                u->pos_valid = 0;
                return TDERR_SeekError;
            }
            u->cur_pos -= (ULONG)step;
        }
    }

    return 0;
}

static BYTE raw_file_read(struct HDFUnit *u, ULONG phys_off, void *buf, ULONG len) {
    BYTE err;
    LONG got;
    err = seek_to_u32(u, phys_off);
    if (err != 0) return err;
    got = Read(u->fh, buf, (LONG)len);
    if (got != (LONG)len) {
        u->pos_valid = 0;
        return TDERR_NotSpecified;
    }
    u->cur_pos += len;
    return 0;
}

static BYTE raw_file_write(struct HDFUnit *u, ULONG phys_off, const void *buf, ULONG len) {
    BYTE err;
    LONG put;
    err = seek_to_u32(u, phys_off);
    if (err != 0) return err;
    put = Write(u->fh, (APTR)buf, (LONG)len);
    if (put != (LONG)len) {
        u->pos_valid = 0;
        return TDERR_NotSpecified;
    }
    u->cur_pos += len;
    return 0;
}

/* --- Dynamic VHD BAT + Sector Bitmap I/O Engine --- */

static BYTE vhd_load_block_bitmap(struct HDFUnit *u, ULONG blk_idx) {
    ULONG bat_sec, bmap_off;
    BYTE err;

    if (u->vhd_cached_blk == blk_idx) {
        return 0;
    }
    bat_sec = u->vhd_bat[blk_idx];
    if (bat_sec == 0xFFFFFFFFUL) {
        return TDERR_SeekError;
    }
    /* Ensure bat_sec * 512 fits in 32-bit physical file offset (< 4GB) */
    if (bat_sec >= 0x00800000UL) {
        return TDERR_SeekError;
    }
    bmap_off = bat_sec << 9;
    err = raw_file_read(u, bmap_off, u->vhd_bmap_cache, u->vhd_bmap_bytes);
    if (err != 0) {
        u->vhd_cached_blk = 0xFFFFFFFFUL;
        return err;
    }
    u->vhd_cached_blk = blk_idx;
    return 0;
}

static int vhd_bmap_test(const UBYTE *bmap, ULONG sec_in_blk) {
    return (bmap[sec_in_blk >> 3] & (UBYTE)(0x80U >> (sec_in_blk & 7U))) != 0;
}

static void vhd_bmap_set(UBYTE *bmap, ULONG sec_in_blk) {
    bmap[sec_in_blk >> 3] |= (UBYTE)(0x80U >> (sec_in_blk & 7U));
}

/* Allocate and append a new sparse block to a Dynamic VHD file in crash-safe order */
static BYTE vhd_alloc_block(struct HDFUnit *u, ULONG blk_idx) {
    ULONG append_off;
    ULONG new_bat_sec;
    ULONG total_blk_bytes;
    ULONG new_end;
    UBYTE *zero_chunk;
    ULONG zsz = 4096;
    ULONG rem, cur;
    BYTE err;

    if (blk_idx >= u->vhd_max_bat) return TDERR_SeekError;

    /* Overwrite old trailing 512-byte footer (align up to 512 boundary if needed) */
    append_off = (u->file_size >= 512) ? (u->file_size - 512UL) : u->file_size;
    append_off = (append_off + 511UL) & ~511UL;

    total_blk_bytes = u->vhd_bmap_bytes + u->vhd_block_size;
    /* Check 32-bit overflow before appending */
    if (append_off > 0xFFFFFFFFUL - (total_blk_bytes + 512UL)) {
        return TDERR_NoMem;
    }
    new_end     = append_off + total_blk_bytes + 512UL;
    new_bat_sec = append_off >> 9;

    zero_chunk = (UBYTE *)AllocMem(zsz, MEMF_PUBLIC | MEMF_CLEAR);
    if (!zero_chunk) {
        zsz = 512;
        zero_chunk = (UBYTE *)AllocMem(zsz, MEMF_PUBLIC | MEMF_CLEAR);
        if (!zero_chunk) return TDERR_NoMem;
    }

    /* 1. Zero-fill new block (sector bitmap + sector data) on disk */
    rem = total_blk_bytes;
    cur = append_off;
    while (rem > 0) {
        ULONG chunk = (rem > zsz) ? zsz : rem;
        err = raw_file_write(u, cur, zero_chunk, chunk);
        if (err != 0) {
            FreeMem(zero_chunk, zsz);
            return err;
        }
        cur += chunk;
        rem -= chunk;
    }
    FreeMem(zero_chunk, zsz);

    /* 2. Write preserved 512-byte "conectix" footer at new end of file */
    err = raw_file_write(u, append_off + total_blk_bytes, u->vhd_footer, 512);
    if (err != 0) return err;

    /* 3. Commit new BAT entry (M68K is already big-endian!) */
    u->vhd_bat[blk_idx] = new_bat_sec;
    err = raw_file_write(u, u->vhd_bat_offset + blk_idx * 4UL, &u->vhd_bat[blk_idx], 4);
    if (err != 0) {
        u->vhd_bat[blk_idx] = 0xFFFFFFFFUL;
        return err;
    }

    u->file_size = new_end;
    dev_memset(u->vhd_bmap_cache, 0, u->vhd_bmap_bytes);
    u->vhd_cached_blk = blk_idx;
    return 0;
}

static BYTE perform_vhd_dyn_read(struct HDFUnit *u, ULONG high_off, ULONG low_off,
                                 UBYTE *dst, ULONG len, ULONG *actual_out) {
    ULONG done = 0;
    UBYTE sec_buf[512];

    if (!u->vhd_bat || !u->vhd_bmap_cache || u->vhd_sec_per_blk == 0) {
        return TDERR_NotSpecified;
    }

    while (done < len) {
        /* Compute 64-bit virtual offset = (high_off:low_off) + done */
        ULONG cur_low  = low_off + done;
        ULONG cur_high = high_off + ((cur_low < low_off) ? 1UL : 0UL);
        ULONG sub_off  = cur_low & 511UL;
        ULONG lba;
        ULONG blk_idx, sec_in_blk, bat_sec;
        BYTE err;

        if (cur_high >= 0x200UL) return TDERR_SeekError;
        lba = (cur_low >> 9) | (cur_high << 23);
        if (lba >= u->virtual_sec512) return TDERR_SeekError;

        blk_idx    = lba / u->vhd_sec_per_blk;
        sec_in_blk = lba % u->vhd_sec_per_blk;
        if (blk_idx >= u->vhd_max_bat) return TDERR_SeekError;

        bat_sec = u->vhd_bat[blk_idx];

        /* Fast path: sector-aligned multi-sector runs within the same VHD block */
        if (sub_off == 0 && (len - done) >= 512UL) {
            ULONG max_rem_secs = (len - done) >> 9;
            ULONG blk_rem_secs = u->vhd_sec_per_blk - sec_in_blk;
            ULONG limit_secs   = (max_rem_secs < blk_rem_secs) ? max_rem_secs : blk_rem_secs;
            if (lba + limit_secs > u->virtual_sec512) {
                limit_secs = u->virtual_sec512 - lba;
            }

            if (bat_sec == 0xFFFFFFFFUL) {
                ULONG zbytes = limit_secs << 9;
                dev_memset(dst + done, 0, zbytes);
                done += zbytes;
                *actual_out = done;
                continue;
            }

            err = vhd_load_block_bitmap(u, blk_idx);
            if (err != 0) return err;

            if (!vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk)) {
                ULONG run = 1;
                while (run < limit_secs && !vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk + run)) {
                    run++;
                }
                dev_memset(dst + done, 0, run << 9);
                done += (run << 9);
                *actual_out = done;
                continue;
            } else {
                ULONG run = 1;
                ULONG data_off;
                while (run < limit_secs && vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk + run)) {
                    run++;
                }
                data_off = (bat_sec << 9) + u->vhd_bmap_bytes + (sec_in_blk << 9);
                err = raw_file_read(u, data_off, dst + done, run << 9);
                if (err != 0) return err;
                done += (run << 9);
                *actual_out = done;
                continue;
            }
        }

        /* Unaligned / partial-sector fallback */
        {
            ULONG chunk = 512UL - sub_off;
            if (chunk > (len - done)) chunk = len - done;

            if (bat_sec == 0xFFFFFFFFUL) {
                dev_memset(dst + done, 0, chunk);
            } else {
                err = vhd_load_block_bitmap(u, blk_idx);
                if (err != 0) return err;
                if (!vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk)) {
                    dev_memset(dst + done, 0, chunk);
                } else {
                    ULONG data_off = (bat_sec << 9) + u->vhd_bmap_bytes + (sec_in_blk << 9);
                    err = raw_file_read(u, data_off, sec_buf, 512);
                    if (err != 0) return err;
                    dev_memcpy(dst + done, sec_buf + sub_off, chunk);
                }
            }
            done += chunk;
            *actual_out = done;
        }
    }

    return 0;
}

static BYTE perform_vhd_dyn_write(struct HDFUnit *u, ULONG high_off, ULONG low_off,
                                  const UBYTE *src, ULONG len, ULONG *actual_out) {
    ULONG done = 0;
    UBYTE sec_buf[512];

    if (!u->vhd_bat || !u->vhd_bmap_cache || u->vhd_sec_per_blk == 0) {
        return TDERR_NotSpecified;
    }

    while (done < len) {
        ULONG cur_low  = low_off + done;
        ULONG cur_high = high_off + ((cur_low < low_off) ? 1UL : 0UL);
        ULONG sub_off  = cur_low & 511UL;
        ULONG lba, blk_idx, sec_in_blk, bat_sec;
        BYTE err;

        if (cur_high >= 0x200UL) return TDERR_SeekError;
        lba = (cur_low >> 9) | (cur_high << 23);
        if (lba >= u->virtual_sec512) return TDERR_SeekError;

        blk_idx    = lba / u->vhd_sec_per_blk;
        sec_in_blk = lba % u->vhd_sec_per_blk;
        if (blk_idx >= u->vhd_max_bat) return TDERR_SeekError;

        if (u->vhd_bat[blk_idx] == 0xFFFFFFFFUL) {
            err = vhd_alloc_block(u, blk_idx);
            if (err != 0) return err;
        } else {
            err = vhd_load_block_bitmap(u, blk_idx);
            if (err != 0) return err;
        }

        bat_sec = u->vhd_bat[blk_idx];

        /* Fast path: sector-aligned multi-sector write within the same VHD block */
        if (sub_off == 0 && (len - done) >= 512UL) {
            ULONG max_rem_secs = (len - done) >> 9;
            ULONG blk_rem_secs = u->vhd_sec_per_blk - sec_in_blk;
            ULONG run          = (max_rem_secs < blk_rem_secs) ? max_rem_secs : blk_rem_secs;
            ULONG data_off, s;
            int bmap_dirty = 0;

            if (lba + run > u->virtual_sec512) {
                run = u->virtual_sec512 - lba;
            }

            data_off = (bat_sec << 9) + u->vhd_bmap_bytes + (sec_in_blk << 9);
            err = raw_file_write(u, data_off, src + done, run << 9);
            if (err != 0) return err;

            for (s = 0; s < run; s++) {
                if (!vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk + s)) {
                    vhd_bmap_set(u->vhd_bmap_cache, sec_in_blk + s);
                    bmap_dirty = 1;
                }
            }
            if (bmap_dirty) {
                err = raw_file_write(u, bat_sec << 9, u->vhd_bmap_cache, u->vhd_bmap_bytes);
                if (err != 0) return err;
            }

            done += (run << 9);
            *actual_out = done;
            continue;
        }

        /* Partial-sector read-modify-write fallback */
        {
            ULONG chunk    = 512UL - sub_off;
            ULONG data_off = (bat_sec << 9) + u->vhd_bmap_bytes + (sec_in_blk << 9);
            if (chunk > (len - done)) chunk = len - done;

            if (vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk)) {
                err = raw_file_read(u, data_off, sec_buf, 512);
                if (err != 0) return err;
            } else {
                dev_memset(sec_buf, 0, 512);
            }

            dev_memcpy(sec_buf + sub_off, src + done, chunk);
            err = raw_file_write(u, data_off, sec_buf, 512);
            if (err != 0) return err;

            if (!vhd_bmap_test(u->vhd_bmap_cache, sec_in_blk)) {
                vhd_bmap_set(u->vhd_bmap_cache, sec_in_blk);
                err = raw_file_write(u, bat_sec << 9, u->vhd_bmap_cache, u->vhd_bmap_bytes);
                if (err != 0) return err;
            }

            done += chunk;
            *actual_out = done;
        }
    }

    return 0;
}

static BYTE perform_read(struct HDFUnit *u, ULONG high_off, ULONG low_off, APTR buf, ULONG len, ULONG *actual_out) {
    BYTE err;
    *actual_out = 0;

    if (!u->active || !u->fh) return TDERR_DiskChanged;
    if (len == 0) return 0;
    if (!buf) return IOERR_BADADDRESS;

    if (u->container_type == HDF_CONT_VHD_DYNAMIC) {
        return perform_vhd_dyn_read(u, high_off, low_off, (UBYTE *)buf, len, actual_out);
    }

    /* Raw HDF or Fixed VHD: virtual bytes [0 .. virtual_size) map 1:1 to file bytes */
    if (high_off != 0 || low_off > u->virtual_size || len > (u->virtual_size - low_off)) {
        return TDERR_SeekError;
    }

    err = raw_file_read(u, low_off, buf, len);
    if (err != 0) return err;

    *actual_out = len;
    return 0;
}

static BYTE perform_write(struct HDFUnit *u, ULONG high_off, ULONG low_off, APTR buf, ULONG len, ULONG *actual_out) {
    BYTE err;
    *actual_out = 0;

    if (!u->active || !u->fh) return TDERR_DiskChanged;
    if (u->read_only) return TDERR_WriteProt;
    if (len == 0) return 0;
    if (!buf) return IOERR_BADADDRESS;

    if (u->container_type == HDF_CONT_VHD_DYNAMIC) {
        return perform_vhd_dyn_write(u, high_off, low_off, (const UBYTE *)buf, len, actual_out);
    }

    /* Raw HDF or Fixed VHD: strictly bounded by virtual_size (protects Fixed VHD footer!) */
    if (high_off != 0 || low_off > u->virtual_size || len > (u->virtual_size - low_off)) {
        return TDERR_SeekError;
    }

    err = raw_file_write(u, low_off, buf, len);
    if (err != 0) return err;

    *actual_out = len;
    return 0;
}

/* Minimal SCSI-Direct emulation for tools/filesystems using HD_SCSICMD */
static BYTE handle_scsi_cmd(struct HDFUnit *u, struct IOStdReq *ior) {
    struct SCSICmd *scsi;
    UBYTE *cdb;
    UBYTE opcode;

    if (!ior->io_Data || ior->io_Length < sizeof(struct SCSICmd)) {
        return IOERR_BADLENGTH;
    }
    scsi = (struct SCSICmd *)ior->io_Data;
    if (!scsi->scsi_Command || scsi->scsi_CmdLength < 6) {
        return IOERR_BADADDRESS;
    }

    cdb = scsi->scsi_Command;
    opcode = cdb[0];
    scsi->scsi_Status      = 0;
    scsi->scsi_CmdActual   = scsi->scsi_CmdLength;
    scsi->scsi_SenseActual = 0;
    scsi->scsi_Actual      = 0;

    switch (opcode) {
        case 0x00: /* TEST UNIT READY */
            if (!u->active || !u->fh) {
                scsi->scsi_Status = 2;
                return TDERR_DiskChanged;
            }
            return 0;

        case 0x12: /* INQUIRY */
        {
            UBYTE inq[36];
            ULONG copy_len;
            dev_memset(inq, 0, sizeof(inq));
            inq[0] = 0x00;
            inq[1] = 0x80;
            inq[2] = 0x02;
            inq[4] = 31;
            dev_memcpy(&inq[8],  "AMIGA   ", 8);
            dev_memcpy(&inq[16], "HDFMount Virtual", 16);
            dev_memcpy(&inq[32], "1.1 ", 4);
            copy_len = (scsi->scsi_Length < sizeof(inq)) ? scsi->scsi_Length : sizeof(inq);
            if (scsi->scsi_Data && copy_len > 0) {
                dev_memcpy((APTR)scsi->scsi_Data, inq, copy_len);
                scsi->scsi_Actual = copy_len;
            }
            return 0;
        }

        case 0x25: /* READ CAPACITY (10) */
        {
            ULONG cap[2];
            if (!u->active || !u->fh) {
                scsi->scsi_Status = 2;
                return TDERR_DiskChanged;
            }
            if (!scsi->scsi_Data || scsi->scsi_Length < 8) {
                return IOERR_BADLENGTH;
            }
            cap[0] = (u->total_blocks > 0) ? (u->total_blocks - 1) : 0;
            cap[1] = u->block_size;
            dev_memcpy((APTR)scsi->scsi_Data, cap, 8);
            scsi->scsi_Actual = 8;
            return 0;
        }

        case 0x08: /* READ (6) */
        case 0x28: /* READ (10) */
        case 0x0A: /* WRITE (6) */
        case 0x2A: /* WRITE (10) */
        {
            ULONG lba, blocks, byte_len, byte_off, actual = 0;
            BYTE err;
            if (opcode == 0x08 || opcode == 0x0A) {
                lba    = (((ULONG)(cdb[1] & 0x1F)) << 16) | (((ULONG)cdb[2]) << 8) | (ULONG)cdb[3];
                blocks = (cdb[4] == 0) ? 256UL : (ULONG)cdb[4];
            } else {
                lba    = (((ULONG)cdb[2]) << 24) | (((ULONG)cdb[3]) << 16) | (((ULONG)cdb[4]) << 8) | (ULONG)cdb[5];
                blocks = (((ULONG)cdb[7]) << 8) | (ULONG)cdb[8];
            }
            byte_off = lba * u->block_size;
            byte_len = blocks * u->block_size;
            if (byte_len > scsi->scsi_Length) {
                byte_len = scsi->scsi_Length;
            }
            if (opcode == 0x08 || opcode == 0x28) {
                err = perform_read(u, 0, byte_off, (APTR)scsi->scsi_Data, byte_len, &actual);
            } else {
                err = perform_write(u, 0, byte_off, (APTR)scsi->scsi_Data, byte_len, &actual);
            }
            scsi->scsi_Actual = actual;
            if (err != 0) scsi->scsi_Status = 2;
            return err;
        }

        default:
            scsi->scsi_Status = 2;
            return HFERR_BadStatus;
    }
}

/* Attach an HDF or VHD image to a free or newly allocated unit inside hdfmount.server */
static BYTE handle_attach(struct HDFDevBase *db, struct IOStdReq *ior) {
    struct HDFAttachReq *req;
    struct FileInfoBlock *fib;
    BPTR lock = 0;
    BPTR fh   = 0;
    ULONG file_size;
    UBYTE ro;
    struct MinNode *n;
    struct HDFUnit *target_unit = NULL;
    ULONG *vhd_bat   = NULL;
    UBYTE *vhd_bmap  = NULL;
    ULONG bat_alloc  = 0;
    ULONG bmap_bytes = 0;
    ULONG sec_per_blk = 0;
    UBYTE footer_copy[512];

    if (!ior->io_Data || ior->io_Length < sizeof(struct HDFAttachReq)) {
        return IOERR_BADLENGTH;
    }
    req = (struct HDFAttachReq *)ior->io_Data;
    req->dos_err = 0;

    fib = (struct FileInfoBlock *)AllocDosObject(DOS_FIB, NULL);
    if (!fib) {
        return TDERR_NoMem;
    }

    lock = Lock((STRPTR)req->file_path, SHARED_LOCK);
    if (!lock) {
        req->dos_err = IoErr();
        FreeDosObject(DOS_FIB, fib);
        return TDERR_NotSpecified;
    }

    if (!Examine(lock, fib) || fib->fib_DirEntryType >= 0) {
        req->dos_err = IoErr();
        UnLock(lock);
        FreeDosObject(DOS_FIB, fib);
        return TDERR_NotSpecified;
    }

    file_size = (ULONG)fib->fib_Size;
    ro = req->read_only;
    if (fib->fib_Protection & FIBF_WRITE) {
        ro = 1;
    }
    FreeDosObject(DOS_FIB, fib);

    if (file_size < 512) {
        UnLock(lock);
        return TDERR_TooFewSecs;
    }

    ObtainSemaphore(&db->lock);

    /* Prevent mounting overlapping partition ranges of the exact same image writable */
    for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
        if (u->active && u->file_lock) {
            if (SameLock(lock, u->file_lock) == LOCK_SAME) {
                /* Dynamic VHD block allocation modifies global BAT/EOF, so disallow dual writable mounts */
                if (req->container_type == HDF_CONT_VHD_DYNAMIC || u->container_type == HDF_CONT_VHD_DYNAMIC ||
                    ranges_overlap(req->low_byte, req->high_byte, u->low_byte, u->high_byte)) {
                    if (!ro || !u->read_only) {
                        ReleaseSemaphore(&db->lock);
                        UnLock(lock);
                        return TDERR_DriveInUse;
                    }
                }
            }
        }
    }

    fh = Open((STRPTR)req->file_path, MODE_OLDFILE);
    if (!fh) {
        req->dos_err = IoErr();
        ReleaseSemaphore(&db->lock);
        UnLock(lock);
        return TDERR_NotSpecified;
    }

    /* If Dynamic VHD, load BAT and 512-byte header/footer copy into MEMF_PUBLIC */
    dev_memset(footer_copy, 0, sizeof(footer_copy));
    if (req->container_type == HDF_CONT_VHD_DYNAMIC) {
        if (req->vhd_max_bat == 0 || req->vhd_max_bat > 262144UL ||
            req->vhd_block_size < 512UL || (req->vhd_block_size & 511UL) != 0) {
            Close(fh);
            ReleaseSemaphore(&db->lock);
            UnLock(lock);
            return TDERR_BadDriveType;
        }
        sec_per_blk = req->vhd_block_size >> 9;
        bmap_bytes  = (((sec_per_blk + 7UL) >> 3) + 511UL) & ~511UL;
        bat_alloc   = req->vhd_max_bat * 4UL;

        vhd_bat  = (ULONG *)AllocMem(bat_alloc, MEMF_PUBLIC);
        vhd_bmap = (UBYTE *)AllocMem(bmap_bytes, MEMF_PUBLIC | MEMF_CLEAR);
        if (!vhd_bat || !vhd_bmap) {
            if (vhd_bat)  FreeMem(vhd_bat, bat_alloc);
            if (vhd_bmap) FreeMem(vhd_bmap, bmap_bytes);
            Close(fh);
            ReleaseSemaphore(&db->lock);
            UnLock(lock);
            return TDERR_NoMem;
        }

        /* Read 512-byte header copy of VHD footer at offset 0 + BAT at vhd_bat_offset */
        if (Seek(fh, 0, OFFSET_BEGINNING) < 0 ||
            Read(fh, footer_copy, 512) != 512 ||
            Seek(fh, (LONG)req->vhd_bat_offset, OFFSET_BEGINNING) < 0 ||
            Read(fh, vhd_bat, (LONG)bat_alloc) != (LONG)bat_alloc) {
            FreeMem(vhd_bat, bat_alloc);
            FreeMem(vhd_bmap, bmap_bytes);
            Close(fh);
            ReleaseSemaphore(&db->lock);
            UnLock(lock);
            return TDERR_SeekError;
        }
    }

    /* Find a completely unused unit (active == 0 && open_cnt == 0), or allocate a new one */
    for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
        struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
        if (!u->active && u->unit.unit_OpenCnt == 0) {
            target_unit = u;
            break;
        }
    }

    if (!target_unit) {
        target_unit = (struct HDFUnit *)AllocMem(sizeof(struct HDFUnit), MEMF_PUBLIC | MEMF_CLEAR);
        if (!target_unit) {
            if (vhd_bat)  FreeMem(vhd_bat, bat_alloc);
            if (vhd_bmap) FreeMem(vhd_bmap, bmap_bytes);
            Close(fh);
            ReleaseSemaphore(&db->lock);
            UnLock(lock);
            return TDERR_NoMem;
        }
        target_unit->unit_num   = db->next_unit_num++;
        target_unit->change_num = 1;
        init_list(&target_unit->change_ints);

        target_unit->list_node.mln_Succ = (struct MinNode *)&db->unit_list.mlh_Tail;
        target_unit->list_node.mln_Pred = db->unit_list.mlh_TailPred;
        db->unit_list.mlh_TailPred->mln_Succ = &target_unit->list_node;
        db->unit_list.mlh_TailPred           = &target_unit->list_node;
    } else {
        free_unit_vhd_buffers(target_unit);
    }

    target_unit->active         = 1;
    target_unit->read_only      = ro;
    target_unit->motor          = 0;
    target_unit->is_rdb         = req->is_rdb;
    target_unit->container_type = req->container_type;
    target_unit->rdb_part_index = req->rdb_part_index;
    target_unit->change_num++;
    target_unit->block_size     = req->block_size ? req->block_size : 512;
    target_unit->cylinders      = req->cylinders;
    target_unit->heads          = req->heads;
    target_unit->sectors        = req->sectors;
    target_unit->total_blocks   = req->total_blocks;
    target_unit->file_size      = file_size;
    target_unit->virtual_size   = req->virtual_size ? req->virtual_size : file_size;
    target_unit->virtual_sec512 = req->virtual_sectors512 ? req->virtual_sectors512 : (target_unit->virtual_size >> 9);
    target_unit->low_byte       = req->low_byte;
    target_unit->high_byte      = req->high_byte;
    target_unit->dos_type       = req->dos_type;

    target_unit->vhd_bat_offset = req->vhd_bat_offset;
    target_unit->vhd_max_bat    = req->vhd_max_bat;
    target_unit->vhd_block_size = req->vhd_block_size;
    target_unit->vhd_sec_per_blk = sec_per_blk;
    target_unit->vhd_bmap_bytes = bmap_bytes;
    target_unit->vhd_bat_alloc  = bat_alloc;
    target_unit->vhd_bat        = vhd_bat;
    target_unit->vhd_bmap_cache = vhd_bmap;
    target_unit->vhd_cached_blk = 0xFFFFFFFFUL;
    dev_memcpy(target_unit->vhd_footer, footer_copy, 512);

    target_unit->fh             = fh;
    target_unit->file_lock      = lock;
    target_unit->cur_pos        = 0;
    target_unit->pos_valid      = 0;
    target_unit->dos_node       = NULL;
    dev_strncpy(target_unit->drive_name, req->drive_name, sizeof(target_unit->drive_name));
    dev_strncpy(target_unit->file_path,  req->file_path,  sizeof(target_unit->file_path));

    req->read_only = ro;
    ior->io_Actual = target_unit->unit_num;

    ReleaseSemaphore(&db->lock);
    fire_change_ints(target_unit);
    return 0;
}

/* Detach and close the HDF/VHD file on unit io_Offset inside hdfmount.server */
static BYTE handle_detach(struct HDFDevBase *db, struct IOStdReq *ior) {
    struct HDFUnit *u;
    BPTR old_fh   = 0;
    BPTR old_lock = 0;

    ObtainSemaphore(&db->lock);
    u = find_unit_locked(db, ior->io_Offset);
    if (!u) {
        ReleaseSemaphore(&db->lock);
        return TDERR_BadUnitNum;
    }

    u->active    = 0;
    u->motor     = 0;
    u->pos_valid = 0;
    u->change_num++;
    old_fh       = u->fh;
    old_lock     = u->file_lock;
    u->fh        = 0;
    u->file_lock = 0;
    u->drive_name[0] = '\0';
    u->file_path[0]  = '\0';
    u->dos_node      = NULL;
    free_unit_vhd_buffers(u);
    ReleaseSemaphore(&db->lock);

    if (old_fh) {
        Close(old_fh);
    }
    if (old_lock) {
        UnLock(old_lock);
    }

    fire_change_ints(u);
    ior->io_Actual = 1;
    return 0;
}

static void handle_server_req(struct HDFDevBase *db, struct IOStdReq *ior) {
    UWORD cmd = ior->io_Command;
    struct HDFUnit *u = (struct HDFUnit *)ior->io_Unit;
    ULONG actual = 0;

    if (cmd == HDFCMD_ATTACH) {
        ior->io_Error = handle_attach(db, ior);
        return;
    }
    if (cmd == HDFCMD_DETACH) {
        ior->io_Error = handle_detach(db, ior);
        return;
    }

    if (!u) {
        ior->io_Error = TDERR_BadUnitNum;
        return;
    }

    if (cmd & TDF_EXTCOM) {
        struct IOExtTD *iotd = (struct IOExtTD *)ior;
        if (iotd->iotd_Count < u->change_num) {
            ior->io_Actual = 0;
            ior->io_Error  = TDERR_DiskChanged;
            return;
        }
        cmd &= (UWORD)(~TDF_EXTCOM);
    }

    switch (cmd) {
        case CMD_READ:
            ior->io_Error  = perform_read(u, 0, ior->io_Offset, ior->io_Data, ior->io_Length, &actual);
            ior->io_Actual = actual;
            break;

        case TD_READ64:
        case NSCMD_TD_READ64:
            ior->io_Error  = perform_read(u, ior->io_Actual, ior->io_Offset, ior->io_Data, ior->io_Length, &actual);
            ior->io_Actual = actual;
            break;

        case CMD_WRITE:
        case TD_FORMAT:
            ior->io_Error  = perform_write(u, 0, ior->io_Offset, ior->io_Data, ior->io_Length, &actual);
            ior->io_Actual = actual;
            break;

        case TD_WRITE64:
        case TD_FORMAT64:
        case NSCMD_TD_WRITE64:
        case NSCMD_TD_FORMAT64:
            ior->io_Error  = perform_write(u, ior->io_Actual, ior->io_Offset, ior->io_Data, ior->io_Length, &actual);
            ior->io_Actual = actual;
            break;

        case CMD_UPDATE:
            ior->io_Actual = 0;
            ior->io_Error  = 0;
            break;

        case HD_SCSICMD:
            ior->io_Error = handle_scsi_cmd(u, ior);
            break;

        default:
            ior->io_Actual = 0;
            ior->io_Error  = IOERR_NOCMD;
            break;
    }
}

void c_server_main(void) {
    struct HDFDevBase *db = g_dev_base;
    struct Process *me = (struct Process *)FindTask(NULL);
    struct MsgPort *port;

    me->pr_WindowPtr = (APTR)-1;

    port = CreateMsgPort();
    if (!port) {
        db->init_ok = -1;
        Signal(db->init_task, db->init_sigmask);
        return;
    }

    db->server_proc = me;
    db->server_port = port;
    db->init_ok     = 1;
    Signal(db->init_task, db->init_sigmask);

    for (;;) {
        struct IOStdReq *ior;
        WaitPort(port);
        while ((ior = (struct IOStdReq *)GetMsg(port)) != NULL) {
            handle_server_req(db, ior);
            ReplyMsg(&ior->io_Message);
        }
    }
}

LONG c_dev_open(struct HDFDevBase *db, struct IOStdReq *ior, ULONG unit_num, ULONG flags) {
    struct HDFUnit *u;
    (void)flags;

    if (unit_num == 0xFFFFFFFFUL) {
        db->dev.dd_Library.lib_OpenCnt++;
        db->dev.dd_Library.lib_Flags &= (UBYTE)(~LIBF_DELEXP);
        ior->io_Unit  = NULL;
        ior->io_Error = 0;
        return 0;
    }

    ObtainSemaphore(&db->lock);
    u = find_unit_locked(db, unit_num);
    if (!u) {
        ReleaseSemaphore(&db->lock);
        ior->io_Unit  = NULL;
        ior->io_Error = TDERR_BadUnitNum;
        return TDERR_BadUnitNum;
    }

    db->dev.dd_Library.lib_OpenCnt++;
    db->dev.dd_Library.lib_Flags &= (UBYTE)(~LIBF_DELEXP);
    u->unit.unit_OpenCnt++;
    ior->io_Unit  = &u->unit;
    ior->io_Error = 0;
    ReleaseSemaphore(&db->lock);
    return 0;
}

LONG c_dev_close(struct HDFDevBase *db, struct IOStdReq *ior) {
    ObtainSemaphore(&db->lock);
    if (ior->io_Unit && ior->io_Unit != (struct Unit *)-1) {
        if (ior->io_Unit->unit_OpenCnt > 0) {
            ior->io_Unit->unit_OpenCnt--;
        }
    }
    if (db->dev.dd_Library.lib_OpenCnt > 0) {
        db->dev.dd_Library.lib_OpenCnt--;
    }
    ior->io_Unit   = (struct Unit *)-1;
    ior->io_Device = (struct Device *)-1;
    ReleaseSemaphore(&db->lock);
    return 0;
}

static void complete_io(struct IOStdReq *ior) {
    if (!(ior->io_Flags & IOF_QUICK)) {
        ReplyMsg(&ior->io_Message);
    }
}

void c_dev_beginio(struct HDFDevBase *db, struct IOStdReq *ior) {
    UWORD raw_cmd = ior->io_Command;
    UWORD base_cmd;
    struct HDFUnit *u = (struct HDFUnit *)ior->io_Unit;

    ior->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    ior->io_Error = 0;

    if (raw_cmd == HDFCMD_ATTACH || raw_cmd == HDFCMD_DETACH) {
        ior->io_Flags &= (UBYTE)(~IOF_QUICK);
        PutMsg(db->server_port, &ior->io_Message);
        return;
    }

    if (raw_cmd == NSCMD_DEVICEQUERY) {
        struct NSDeviceQueryResult *qr = (struct NSDeviceQueryResult *)ior->io_Data;
        if (!qr || ior->io_Length < sizeof(struct NSDeviceQueryResult)) {
            ior->io_Error = IOERR_BADLENGTH;
        } else {
            qr->nsdqr_DevQueryFormat    = 0;
            qr->nsdqr_SizeAvailable     = sizeof(struct NSDeviceQueryResult);
            qr->nsdqr_DeviceType        = NSDEVTYPE_TRACKDISK;
            qr->nsdqr_DeviceSubType     = 0;
            qr->nsdqr_SupportedCommands = (APTR)g_supported_cmds;
            ior->io_Actual              = sizeof(struct NSDeviceQueryResult);
        }
        complete_io(ior);
        return;
    }

    if (!u) {
        ior->io_Error = TDERR_BadUnitNum;
        complete_io(ior);
        return;
    }

    if (raw_cmd & TDF_EXTCOM) {
        struct IOExtTD *iotd = (struct IOExtTD *)ior;
        if (iotd->iotd_Count < u->change_num) {
            ior->io_Actual = 0;
            ior->io_Error  = TDERR_DiskChanged;
            complete_io(ior);
            return;
        }
        base_cmd = (UWORD)(raw_cmd & (~TDF_EXTCOM));
    } else {
        base_cmd = raw_cmd;
    }

    switch (base_cmd) {
        case CMD_RESET:
        case CMD_CLEAR:
        case CMD_STOP:
        case CMD_START:
        case CMD_FLUSH:
        case TD_SEEK:
        case TD_SEEK64:
        case NSCMD_TD_SEEK64:
        case TD_EJECT:
            ior->io_Actual = 0;
            complete_io(ior);
            return;

        case TD_MOTOR:
            ior->io_Actual = u->motor;
            u->motor       = (ior->io_Length != 0) ? 1 : 0;
            complete_io(ior);
            return;

        case TD_CHANGENUM:
            ior->io_Actual = u->change_num;
            complete_io(ior);
            return;

        case TD_CHANGESTATE:
            ior->io_Actual = (u->active && u->fh != 0) ? 0 : 1;
            complete_io(ior);
            return;

        case TD_PROTSTATUS:
            ior->io_Actual = u->read_only ? 1 : 0;
            complete_io(ior);
            return;

        case TD_GETDRIVETYPE:
            ior->io_Actual = DRIVE3_5;
            complete_io(ior);
            return;

        case TD_GETNUMTRACKS:
            ior->io_Actual = u->cylinders * u->heads;
            complete_io(ior);
            return;

        case TD_GETGEOMETRY:
        {
            struct DriveGeometry *dg = (struct DriveGeometry *)ior->io_Data;
            if (!dg || ior->io_Length < sizeof(struct DriveGeometry)) {
                ior->io_Error = IOERR_BADLENGTH;
            } else {
                dev_memset(dg, 0, sizeof(struct DriveGeometry));
                dg->dg_SectorSize   = u->block_size ? u->block_size : 512;
                dg->dg_TotalSectors = u->total_blocks;
                dg->dg_Cylinders    = u->cylinders;
                dg->dg_CylSectors   = u->heads * u->sectors;
                dg->dg_Heads        = u->heads;
                dg->dg_TrackSectors = u->sectors;
                dg->dg_BufMemType   = MEMF_PUBLIC;
                dg->dg_DeviceType   = DG_DIRECT_ACCESS;
                dg->dg_Flags        = DGF_REMOVABLE;
                ior->io_Actual      = sizeof(struct DriveGeometry);
            }
            complete_io(ior);
            return;
        }

        case TD_REMOVE:
            Forbid();
            u->legacy_rem_int = (struct Interrupt *)ior->io_Data;
            Permit();
            ior->io_Actual = 0;
            complete_io(ior);
            return;

        case TD_ADDCHANGEINT:
            ior->io_Flags &= (UBYTE)(~IOF_QUICK);
            Forbid();
            ior->io_Message.mn_Node.ln_Succ = (struct Node *)&u->change_ints.lh_Tail;
            ior->io_Message.mn_Node.ln_Pred = u->change_ints.lh_TailPred;
            u->change_ints.lh_TailPred->ln_Succ = &ior->io_Message.mn_Node;
            u->change_ints.lh_TailPred          = &ior->io_Message.mn_Node;
            Permit();
            return;

        case TD_REMCHANGEINT:
            Forbid();
            if (ior->io_Message.mn_Node.ln_Succ && ior->io_Message.mn_Node.ln_Pred) {
                Remove(&ior->io_Message.mn_Node);
                ior->io_Message.mn_Node.ln_Succ = NULL;
                ior->io_Message.mn_Node.ln_Pred = NULL;
            }
            Permit();
            ior->io_Actual = 0;
            complete_io(ior);
            return;

        case CMD_READ:
        case CMD_WRITE:
        case CMD_UPDATE:
        case TD_FORMAT:
        case TD_READ64:
        case TD_WRITE64:
        case TD_FORMAT64:
        case NSCMD_TD_READ64:
        case NSCMD_TD_WRITE64:
        case NSCMD_TD_FORMAT64:
        case HD_SCSICMD:
            ior->io_Flags &= (UBYTE)(~IOF_QUICK);
            PutMsg(db->server_port, &ior->io_Message);
            return;

        default:
            ior->io_Actual = 0;
            ior->io_Error  = IOERR_NOCMD;
            complete_io(ior);
            return;
    }
}

LONG c_dev_abortio(struct HDFDevBase *db, struct IOStdReq *ior) {
    (void)db;
    (void)ior;
    return IOERR_NOCMD;
}

struct HDFDevBase *c_hdfdev_install(struct ExecBase *sys) {
    struct HDFDevBase *existing;
    struct HDFDevBase *db;
    BYTE sig;
    struct TagItem proc_tags[10];

    SysBase = sys;

    Forbid();
    existing = (struct HDFDevBase *)FindName(&SysBase->DeviceList, (STRPTR)g_dev_name);
    Permit();
    if (existing) {
        return existing;
    }

    DOSBase = (struct DosLibrary *)OpenLibrary((STRPTR)"dos.library", 36);
    if (!DOSBase) {
        return NULL;
    }

    db = (struct HDFDevBase *)MakeLibrary((CONST_APTR)g_func_vectors, NULL, NULL,
                                          sizeof(struct HDFDevBase), 0);
    if (!db) {
        CloseLibrary((struct Library *)DOSBase);
        return NULL;
    }

    db->dev.dd_Library.lib_Node.ln_Type = NT_DEVICE;
    db->dev.dd_Library.lib_Node.ln_Pri  = 0;
    db->dev.dd_Library.lib_Node.ln_Name = (char *)g_dev_name;
    db->dev.dd_Library.lib_Flags        = LIBF_SUMUSED | LIBF_CHANGED;
    db->dev.dd_Library.lib_Version      = 1;
    db->dev.dd_Library.lib_Revision     = 1;
    db->dev.dd_Library.lib_IdString     = (char *)g_dev_id;

    db->magic         = HDFDEV_MAGIC;
    db->api_version   = HDFDEV_API_VERSION;
    db->sys_base      = SysBase;
    db->dos_base      = DOSBase;
    db->next_unit_num = 0;
    InitSemaphore(&db->lock);
    init_minlist(&db->unit_list);

    sig = AllocSignal(-1);
    if (sig < 0) {
        FreeMem((UBYTE *)db - db->dev.dd_Library.lib_NegSize,
                db->dev.dd_Library.lib_NegSize + db->dev.dd_Library.lib_PosSize);
        CloseLibrary((struct Library *)DOSBase);
        return NULL;
    }

    db->init_task    = FindTask(NULL);
    db->init_sigmask = 1UL << sig;
    db->init_ok      = 0;
    g_dev_base       = db;

    proc_tags[0].ti_Tag = NP_Entry;       proc_tags[0].ti_Data = (ULONG)server_proc_entry;
    proc_tags[1].ti_Tag = NP_Name;        proc_tags[1].ti_Data = (ULONG)g_server_name;
    proc_tags[2].ti_Tag = NP_Priority;    proc_tags[2].ti_Data = 5;
    proc_tags[3].ti_Tag = NP_StackSize;   proc_tags[3].ti_Data = 8192;
    proc_tags[4].ti_Tag = NP_CurrentDir;  proc_tags[4].ti_Data = 0;
    proc_tags[5].ti_Tag = NP_HomeDir;     proc_tags[5].ti_Data = 0;
    proc_tags[6].ti_Tag = NP_WindowPtr;   proc_tags[6].ti_Data = (ULONG)-1;
    proc_tags[7].ti_Tag = NP_ConsoleTask; proc_tags[7].ti_Data = 0;
    proc_tags[8].ti_Tag = NP_CopyVars;    proc_tags[8].ti_Data = FALSE;
    proc_tags[9].ti_Tag = TAG_DONE;       proc_tags[9].ti_Data = 0;

    if (!CreateNewProc(proc_tags)) {
        FreeSignal(sig);
        FreeMem((UBYTE *)db - db->dev.dd_Library.lib_NegSize,
                db->dev.dd_Library.lib_NegSize + db->dev.dd_Library.lib_PosSize);
        CloseLibrary((struct Library *)DOSBase);
        return NULL;
    }

    Wait(db->init_sigmask);
    FreeSignal(sig);

    if (db->init_ok != 1) {
        FreeMem((UBYTE *)db - db->dev.dd_Library.lib_NegSize,
                db->dev.dd_Library.lib_NegSize + db->dev.dd_Library.lib_PosSize);
        CloseLibrary((struct Library *)DOSBase);
        return NULL;
    }

    AddDevice(&db->dev);
    return db;
}
