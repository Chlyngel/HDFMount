/*
 * hunk_loader.c - Relocates and installs the embedded hdfmount.device Hunk image
 * into MEMF_PUBLIC memory so the block device survives HDFMount GUI/CLI exit.
 */

#include "hunk_loader.h"
#include "hdfdev_blob.h"

#include <stdio.h>
#include <string.h>

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/doshunks.h>
#include <proto/exec.h>

#define MAX_DRIVER_HUNKS 16

typedef struct HDFDevBase *(*driver_install_fn)(struct ExecBase *sysBase);

static ULONG rd_be32(const UBYTE *buf, ULONG *pos, ULONG limit, int *ok) {
    ULONG v;
    if (*pos + 4 > limit) {
        *ok = 0;
        return 0;
    }
    v = (((ULONG)buf[*pos]) << 24) |
        (((ULONG)buf[*pos + 1]) << 16) |
        (((ULONG)buf[*pos + 2]) << 8) |
        ((ULONG)buf[*pos + 3]);
    *pos += 4;
    return v;
}

static UWORD rd_be16(const UBYTE *buf, ULONG *pos, ULONG limit, int *ok) {
    UWORD v;
    if (*pos + 2 > limit) {
        *ok = 0;
        return 0;
    }
    v = (UWORD)((((UWORD)buf[*pos]) << 8) | ((UWORD)buf[*pos + 1]));
    *pos += 2;
    return v;
}

static void free_hunks(UBYTE **ptrs, ULONG *sizes, ULONG count) {
    ULONG i;
    for (i = 0; i < count; i++) {
        if (ptrs[i] && sizes[i]) {
            FreeMem(ptrs[i], sizes[i]);
            ptrs[i]  = NULL;
            sizes[i] = 0;
        }
    }
}

struct HDFDevBase *hdfdev_get_or_install(int create_if_missing, char *err_buf, unsigned int err_size) {
    struct HDFDevBase *dev;
    const UBYTE *blob = g_hdfdev_blob;
    ULONG limit = g_hdfdev_blob_len;
    ULONG pos = 0;
    int ok = 1;
    ULONG hdr_id, str_longs, table_size, first_hunk, last_hunk, num_hunks, i, cur_hunk;
    UBYTE *hunk_ptrs[MAX_DRIVER_HUNKS];
    ULONG  hunk_sizes[MAX_DRIVER_HUNKS];
    driver_install_fn install_fn;

    if (err_buf && err_size > 0) err_buf[0] = '\0';

    Forbid();
    dev = (struct HDFDevBase *)FindName(&SysBase->DeviceList, (STRPTR)HDFDEV_NAME);
    Permit();

    if (dev) {
        if (dev->magic != HDFDEV_MAGIC || dev->api_version != HDFDEV_API_VERSION) {
            if (err_buf && err_size > 0) {
                snprintf(err_buf, err_size, "Incompatible %s version in memory", HDFDEV_NAME);
            }
            return NULL;
        }
        return dev;
    }

    if (!create_if_missing) {
        return NULL;
    }

    memset(hunk_ptrs, 0, sizeof(hunk_ptrs));
    memset(hunk_sizes, 0, sizeof(hunk_sizes));

    hdr_id = rd_be32(blob, &pos, limit, &ok);
    if (!ok || hdr_id != HUNK_HEADER) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Invalid driver HUNK_HEADER");
        return NULL;
    }

    /* Skip resident library name list (normally empty: single 0 longword) */
    while (ok) {
        str_longs = rd_be32(blob, &pos, limit, &ok);
        if (str_longs == 0) break;
        pos += str_longs * 4;
        if (pos > limit) ok = 0;
    }

    table_size = rd_be32(blob, &pos, limit, &ok);
    first_hunk = rd_be32(blob, &pos, limit, &ok);
    last_hunk  = rd_be32(blob, &pos, limit, &ok);
    (void)table_size;

    if (!ok || last_hunk < first_hunk) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Corrupt driver hunk table");
        return NULL;
    }

    num_hunks = last_hunk - first_hunk + 1;
    if (num_hunks == 0 || num_hunks > MAX_DRIVER_HUNKS) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Too many driver hunks (%lu)", (unsigned long)num_hunks);
        return NULL;
    }

    for (i = 0; i < num_hunks; i++) {
        ULONG raw_sz = rd_be32(blob, &pos, limit, &ok);
        ULONG mem_flags = MEMF_PUBLIC | MEMF_CLEAR;
        ULONG byte_sz;
        if ((raw_sz & 0xC0000000UL) == 0xC0000000UL) {
            /* Extended memory attribute longword follows */
            mem_flags |= rd_be32(blob, &pos, limit, &ok);
        } else if (raw_sz & 0x40000000UL) {
            mem_flags |= MEMF_CHIP;
        }
        if (!ok) break;

        byte_sz = (raw_sz & 0x3FFFFFFFUL) * 4;
        if (byte_sz == 0) byte_sz = 4;
        hunk_ptrs[i] = (UBYTE *)AllocMem(byte_sz, mem_flags);
        if (!hunk_ptrs[i]) {
            free_hunks(hunk_ptrs, hunk_sizes, num_hunks);
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Out of memory loading %s", HDFDEV_NAME);
            return NULL;
        }
        hunk_sizes[i] = byte_sz;
    }

    if (!ok) {
        free_hunks(hunk_ptrs, hunk_sizes, num_hunks);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Truncated driver hunk sizes");
        return NULL;
    }

    cur_hunk = 0;
    while (ok && cur_hunk < num_hunks && pos < limit) {
        ULONG htype = rd_be32(blob, &pos, limit, &ok) & 0x3FFFFFFFUL;
        if (!ok) break;

        switch (htype) {
            case HUNK_CODE:
            case HUNK_DATA:
            {
                ULONG longs = rd_be32(blob, &pos, limit, &ok);
                ULONG bytes = longs * 4;
                if (!ok || pos + bytes > limit || bytes > hunk_sizes[cur_hunk]) {
                    ok = 0;
                    break;
                }
                memcpy(hunk_ptrs[cur_hunk], blob + pos, bytes);
                pos += bytes;
                break;
            }

            case HUNK_BSS:
                (void)rd_be32(blob, &pos, limit, &ok);
                break;

            case HUNK_RELOC32:
                while (ok) {
                    ULONG nrel = rd_be32(blob, &pos, limit, &ok);
                    ULONG target, base, r;
                    if (!ok || nrel == 0) break;
                    target = rd_be32(blob, &pos, limit, &ok);
                    if (!ok || target >= num_hunks) {
                        ok = 0;
                        break;
                    }
                    base = (ULONG)hunk_ptrs[target];
                    for (r = 0; r < nrel; r++) {
                        ULONG off = rd_be32(blob, &pos, limit, &ok);
                        if (!ok || off + 4 > hunk_sizes[cur_hunk]) {
                            ok = 0;
                            break;
                        }
                        *(ULONG *)(hunk_ptrs[cur_hunk] + off) += base;
                    }
                }
                break;

            case HUNK_RELOC32SHORT:
            case HUNK_DREL32:
                while (ok) {
                    UWORD nrel = rd_be16(blob, &pos, limit, &ok);
                    UWORD target, r;
                    ULONG base;
                    if (!ok || nrel == 0) break;
                    target = rd_be16(blob, &pos, limit, &ok);
                    if (!ok || target >= num_hunks) {
                        ok = 0;
                        break;
                    }
                    base = (ULONG)hunk_ptrs[target];
                    for (r = 0; r < nrel; r++) {
                        UWORD off = rd_be16(blob, &pos, limit, &ok);
                        if (!ok || (ULONG)off + 4 > hunk_sizes[cur_hunk]) {
                            ok = 0;
                            break;
                        }
                        *(ULONG *)(hunk_ptrs[cur_hunk] + off) += base;
                    }
                }
                if (pos & 2) pos += 2;
                break;

            case HUNK_SYMBOL:
                while (ok) {
                    ULONG slen = rd_be32(blob, &pos, limit, &ok);
                    if (!ok || slen == 0) break;
                    pos += slen * 4 + 4;
                    if (pos > limit) ok = 0;
                }
                break;

            case HUNK_DEBUG:
            {
                ULONG dlen = rd_be32(blob, &pos, limit, &ok);
                pos += dlen * 4;
                if (pos > limit) ok = 0;
                break;
            }

            case HUNK_END:
                cur_hunk++;
                break;

            default:
                ok = 0;
                break;
        }
    }

    if (!ok || cur_hunk != num_hunks) {
        free_hunks(hunk_ptrs, hunk_sizes, num_hunks);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Failed relocating %s hunks", HDFDEV_NAME);
        return NULL;
    }

    if (SysBase->LibNode.lib_Version >= 37) {
        CacheClearU();
    }

    install_fn = (driver_install_fn)hunk_ptrs[0];
    dev = install_fn(SysBase);
    if (!dev) {
        free_hunks(hunk_ptrs, hunk_sizes, num_hunks);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Failed starting %s server", HDFDEV_NAME);
        return NULL;
    }

    return dev;
}
