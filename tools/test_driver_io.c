/*
 * test_driver_io.c - 68000 integration test for hunk_loader + resident hdfmount.device
 * Tests HDFCMD_ATTACH, CMD_READ, CMD_WRITE, Dynamic VHD sparse block allocation,
 * Fixed VHD footer boundary protection, TD_GETGEOMETRY, NSCMD_DEVICEQUERY, and HDFCMD_DETACH.
 */

#include "hdfdev.h"
#include "hunk_loader.h"
#include "hdf_inspect.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <exec/types.h>
#include <devices/trackdisk.h>
#include <devices/newstyle.h>
#include <proto/exec.h>
#include <proto/dos.h>

/* Invoke the resident device's actual M68K negative LVO jump-table vectors directly
 * (vamos's stub OpenDevice/DoIO only routes built-in Python devices, whereas real
 * AmigaOS Exec jumps to -6(a6) Open, -12(a6) Close, and -30(a6) BeginIO). */
static LONG call_lvo_open(struct HDFDevBase *db, struct IOStdReq *ior, ULONG unit, ULONG flags) {
    register LONG res __asm("d0");
    ior->io_Device = &db->dev;
    __asm volatile (
        "movem.l %%d2-%%d7/%%a2-%%a6,-(%%sp)\n\t"
        "move.l %1,%%a6\n\t"
        "move.l %2,%%a1\n\t"
        "move.l %3,%%d0\n\t"
        "move.l %4,%%d1\n\t"
        "jsr -6(%%a6)\n\t"
        "movem.l (%%sp)+,%%d2-%%d7/%%a2-%%a6"
        : "=r"(res)
        : "r"(db), "r"(ior), "r"(unit), "r"(flags)
        : "d1", "a0", "a1", "cc", "memory"
    );
    return res;
}

static void call_lvo_close(struct HDFDevBase *db, struct IOStdReq *ior) {
    __asm volatile (
        "movem.l %%d2-%%d7/%%a2-%%a6,-(%%sp)\n\t"
        "move.l %0,%%a6\n\t"
        "move.l %1,%%a1\n\t"
        "jsr -12(%%a6)\n\t"
        "movem.l (%%sp)+,%%d2-%%d7/%%a2-%%a6"
        :
        : "r"(db), "r"(ior)
        : "d0", "d1", "a0", "a1", "cc", "memory"
    );
}

static BYTE call_lvo_doio(struct HDFDevBase *db, struct IOStdReq *ior) {
    struct MsgPort *rp = ior->io_Message.mn_ReplyPort;
    ior->io_Flags = IOF_QUICK;
    __asm volatile (
        "movem.l %%d2-%%d7/%%a2-%%a6,-(%%sp)\n\t"
        "move.l %0,%%a6\n\t"
        "move.l %1,%%a1\n\t"
        "jsr -30(%%a6)\n\t"
        "movem.l (%%sp)+,%%d2-%%d7/%%a2-%%a6"
        :
        : "r"(db), "r"(ior)
        : "d0", "d1", "a0", "a1", "cc", "memory"
    );
    if (!(ior->io_Flags & IOF_QUICK)) {
        WaitPort(rp);
        (void)GetMsg(rp);
    }
    return ior->io_Error;
}

static int send_ctrl(struct HDFDevBase *db, UWORD cmd, ULONG off, APTR data, ULONG len, ULONG *actual_out, BYTE *err_out) {
    struct MsgPort *port = CreateMsgPort();
    struct IOStdReq *ior;
    if (!port) return 0;
    ior = (struct IOStdReq *)CreateIORequest(port, sizeof(struct IOStdReq));
    if (!ior) { DeleteMsgPort(port); return 0; }
    if (call_lvo_open(db, ior, 0xFFFFFFFFUL, 0) != 0) {
        DeleteIORequest((struct IORequest *)ior);
        DeleteMsgPort(port);
        return 0;
    }
    ior->io_Command = cmd;
    ior->io_Offset  = off;
    ior->io_Data    = data;
    ior->io_Length  = len;
    (void)call_lvo_doio(db, ior);
    if (actual_out) *actual_out = ior->io_Actual;
    if (err_out)    *err_out    = ior->io_Error;
    call_lvo_close(db, ior);
    DeleteIORequest((struct IORequest *)ior);
    DeleteMsgPort(port);
    return 1;
}

int main(int argc, char **argv) {
    char err[160];
    struct HDFDevBase *db;
    HDFImageInfo *info;
    struct HDFAttachReq areq;
    ULONG unit_num = 0;
    BYTE io_err = 0;
    struct MsgPort *port;
    struct IOStdReq *ior;
    UBYTE *buf;
    int i;

    if (argc < 3) {
        printf("Usage: test_driver_io <dyn.vhd> <fixed.vhd>\n");
        return 10;
    }

    db = hdfdev_get_or_install(1, err, sizeof(err));
    if (!db) {
        printf("FAIL: hdfdev_get_or_install: %s\n", err);
        return 20;
    }
    printf("OK: Installed resident %s at %p\n", HDFDEV_NAME, (void *)db);

    info = (HDFImageInfo *)calloc(1, sizeof(HDFImageInfo));
    buf  = (UBYTE *)calloc(1, 2048);
    if (!info || !buf) return 20;

    /* --- Test A: Dynamic VHD Read + Sparse Block Allocation Write + Detach --- */
    if (!hdf_inspect_file(argv[1], info, err, sizeof(err))) {
        printf("FAIL: inspect dyn vhd: %s\n", err);
        return 20;
    }

    memset(&areq, 0, sizeof(areq));
    snprintf(areq.file_path,  sizeof(areq.file_path),  "%s", info->file_path);
    snprintf(areq.drive_name, sizeof(areq.drive_name), "HDF0");
    areq.block_size         = info->dev_block_size;
    areq.cylinders          = info->dev_cylinders;
    areq.heads              = info->dev_heads;
    areq.sectors            = info->dev_sectors;
    areq.total_blocks       = info->dev_total_blocks;
    areq.virtual_size       = info->virtual_size;
    areq.virtual_sectors512 = info->virtual_sec512;
    areq.low_byte           = 0;
    areq.high_byte          = info->virtual_size;
    areq.dos_type           = info->parts[0].dos_type;
    areq.container_type     = info->container_type;
    areq.vhd_bat_offset     = info->vhd_bat_offset;
    areq.vhd_max_bat        = info->vhd_max_bat;
    areq.vhd_block_size     = info->vhd_block_size;

    if (!send_ctrl(db, HDFCMD_ATTACH, 0, &areq, sizeof(areq), &unit_num, &io_err) || io_err != 0) {
        printf("FAIL: HDFCMD_ATTACH dyn vhd err=%d\n", (int)io_err);
        return 20;
    }
    printf("OK: Attached Dynamic VHD on unit %lu\n", (unsigned long)unit_num);

    port = CreateMsgPort();
    ior  = (struct IOStdReq *)CreateIORequest(port, sizeof(struct IOStdReq));
    if (call_lvo_open(db, ior, unit_num, 0) != 0) {
        printf("FAIL: OpenDevice unit %lu\n", (unsigned long)unit_num);
        return 20;
    }

    /* Query geometry & NSD */
    {
        struct DriveGeometry dg;
        struct NSDeviceQueryResult nsd;
        ior->io_Command = TD_GETGEOMETRY;
        ior->io_Data    = &dg;
        ior->io_Length  = sizeof(dg);
        call_lvo_doio(db, ior);
        if (ior->io_Error != 0 || dg.dg_TotalSectors != info->dev_total_blocks) {
            printf("FAIL: TD_GETGEOMETRY err=%d\n", (int)ior->io_Error);
            return 20;
        }

        ior->io_Command = NSCMD_DEVICEQUERY;
        ior->io_Data    = &nsd;
        ior->io_Length  = sizeof(nsd);
        call_lvo_doio(db, ior);
        if (ior->io_Error != 0 || nsd.nsdqr_DeviceType != NSDEVTYPE_TRACKDISK) {
            printf("FAIL: NSCMD_DEVICEQUERY err=%d\n", (int)ior->io_Error);
            return 20;
        }
    }

    /* Read bootblock ("DOS\3") */
    ior->io_Command = CMD_READ;
    ior->io_Offset  = 0;
    ior->io_Data    = buf;
    ior->io_Length  = 512;
    call_lvo_doio(db, ior);
    if (ior->io_Error != 0 || memcmp(buf, "DOS\x03", 4) != 0) {
        printf("FAIL: CMD_READ bootblock err=%d\n", (int)ior->io_Error);
        return 20;
    }

    /* Read unallocated sparse block #3 (offset 3 * 524288 = 1572864) -> must be zeros */
    memset(buf, 0xAA, 1024);
    ior->io_Command = CMD_READ;
    ior->io_Offset  = 3UL * 524288UL;
    ior->io_Data    = buf;
    ior->io_Length  = 1024;
    call_lvo_doio(db, ior);
    if (ior->io_Error != 0) {
        printf("FAIL: CMD_READ sparse block err=%d\n", (int)ior->io_Error);
        return 20;
    }
    for (i = 0; i < 1024; i++) {
        if (buf[i] != 0) {
            printf("FAIL: sparse read non-zero at %d\n", i);
            return 20;
        }
    }

    /* Write 1024 bytes into unallocated sparse block #3 -> allocates block + updates BAT */
    for (i = 0; i < 1024; i++) {
        buf[i] = (UBYTE)((i * 7 + 0x3D) & 0xFF);
    }
    memcpy(buf, "AMIGA_DYN_VHD_SPARSE_WRITE_OK!", 30);

    ior->io_Command = CMD_WRITE;
    ior->io_Offset  = 3UL * 524288UL + 1024UL; /* sectors 2 & 3 of block #3 */
    ior->io_Data    = buf;
    ior->io_Length  = 1024;
    call_lvo_doio(db, ior);
    if (ior->io_Error != 0 || ior->io_Actual != 1024) {
        printf("FAIL: CMD_WRITE sparse block err=%d actual=%lu\n",
               (int)ior->io_Error, (unsigned long)ior->io_Actual);
        return 20;
    }

    /* Read back sectors 1..4 of block #3 (sector 1 = zero, sectors 2..3 = pattern, sector 4 = zero) */
    memset(buf, 0xEE, 2048);
    ior->io_Command = CMD_READ;
    ior->io_Offset  = 3UL * 524288UL + 512UL;
    ior->io_Data    = buf;
    ior->io_Length  = 2048;
    call_lvo_doio(db, ior);
    if (ior->io_Error != 0) {
        printf("FAIL: CMD_READ after sparse write err=%d\n", (int)ior->io_Error);
        return 20;
    }
    for (i = 0; i < 512; i++) {
        if (buf[i] != 0 || buf[1536 + i] != 0) {
            printf("FAIL: neighboring sector in new VHD block not zero!\n");
            return 20;
        }
    }
    if (memcmp(buf + 512, "AMIGA_DYN_VHD_SPARSE_WRITE_OK!", 30) != 0) {
        printf("FAIL: readback mismatch on newly allocated Dynamic VHD block!\n");
        return 20;
    }
    printf("OK: Dynamic VHD sparse block allocation + readback verified!\n");

    call_lvo_close(db, ior);
    if (!send_ctrl(db, HDFCMD_DETACH, unit_num, NULL, 0, NULL, &io_err) || io_err != 0) {
        printf("FAIL: HDFCMD_DETACH err=%d\n", (int)io_err);
        return 20;
    }

    /* --- Test B: Re-assign Fixed VHD (reusing freed unit 0!) & Footer Protection --- */
    if (!hdf_inspect_file(argv[2], info, err, sizeof(err))) {
        printf("FAIL: inspect fixed vhd: %s\n", err);
        return 20;
    }
    memset(&areq, 0, sizeof(areq));
    snprintf(areq.file_path,  sizeof(areq.file_path),  "%s", info->file_path);
    snprintf(areq.drive_name, sizeof(areq.drive_name), "HDF0");
    areq.block_size         = info->dev_block_size;
    areq.cylinders          = info->dev_cylinders;
    areq.heads              = info->dev_heads;
    areq.sectors            = info->dev_sectors;
    areq.total_blocks       = info->dev_total_blocks;
    areq.virtual_size       = info->virtual_size;
    areq.virtual_sectors512 = info->virtual_sec512;
    areq.low_byte           = 0;
    areq.high_byte          = info->virtual_size;
    areq.dos_type           = info->parts[0].dos_type;
    areq.container_type     = info->container_type;

    if (!send_ctrl(db, HDFCMD_ATTACH, 0, &areq, sizeof(areq), &unit_num, &io_err) || io_err != 0) {
        printf("FAIL: HDFCMD_ATTACH fixed vhd err=%d\n", (int)io_err);
        return 20;
    }
    printf("OK: Re-assigned Fixed VHD on reused unit %lu\n", (unsigned long)unit_num);

    if (call_lvo_open(db, ior, unit_num, 0) != 0) {
        printf("FAIL: OpenDevice fixed vhd\n");
        return 20;
    }

    /* Attempt out-of-bounds write into trailing 512-byte VHD footer -> must fail with TDERR_SeekError! */
    ior->io_Command = CMD_WRITE;
    ior->io_Offset  = info->virtual_size;
    ior->io_Data    = buf;
    ior->io_Length  = 512;
    call_lvo_doio(db, ior);
    if (ior->io_Error != TDERR_SeekError) {
        printf("FAIL: Fixed VHD footer write was not blocked (err=%d)!\n", (int)ior->io_Error);
        return 20;
    }
    printf("OK: Fixed VHD trailing footer protected from overwrite!\n");

    call_lvo_close(db, ior);
    (void)send_ctrl(db, HDFCMD_DETACH, unit_num, NULL, 0, NULL, &io_err);

    DeleteIORequest((struct IORequest *)ior);
    DeleteMsgPort(port);
    free(buf);
    free(info);
    printf("ALL 68000 DRIVER I/O TESTS PASSED!\n");
    return 0;
}
