/*
 * mounter.c - Assigns (mounts) and unassigns (unmounts) HDF drives in AmigaOS
 * using resident hdfmount.device, expansion.library (MakeDosNode / AddDosNode),
 * FileSystem.resource / L: handlers, and safe DosList teardown.
 */

#include "mounter.h"
#include "hdfdev.h"
#include "hunk_loader.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include <exec/types.h>
#include <exec/memory.h>
#include <devices/trackdisk.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <libraries/expansion.h>
#include <resources/filesysres.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/expansion.h>

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static void bstr_to_cstr(BSTR bstr, char *out, unsigned int out_sz) {
    const UBYTE *p = (const UBYTE *)BADDR(bstr);
    unsigned int len, i;
    if (!p || out_sz == 0) {
        if (out_sz > 0) out[0] = '\0';
        return;
    }
    len = p[0];
    if (len >= out_sz) len = out_sz - 1;
    for (i = 0; i < len; i++) {
        out[i] = (char)p[1 + i];
    }
    out[len] = '\0';
}

static BSTR alloc_public_bstr(const char *str) {
    ULONG len = (ULONG)strlen(str);
    UBYTE *mem;
    if (len > 254) len = 254;
    mem = (UBYTE *)AllocMem(len + 2, MEMF_PUBLIC | MEMF_CLEAR);
    if (!mem) return 0;
    mem[0] = (UBYTE)len;
    memcpy(mem + 1, str, len);
    mem[1 + len] = '\0';
    return MKBADDR(mem);
}

int mount_normalize_drive_name(const char *input, char *out_name, unsigned int out_size) {
    unsigned int i = 0;
    const char *s = input;

    if (!out_name || out_size < 2) return 0;
    out_name[0] = '\0';
    if (!s) return 0;

    while (*s == ' ' || *s == '\t') s++;
    while (*s && *s != ':' && *s != ' ' && *s != '\t') {
        unsigned char c = (unsigned char)*s++;
        if (c < 33 || c == '/' || c == '"' || c == '*' || c == '?' || c == '#') {
            return 0;
        }
        if (i + 1 >= out_size || i >= 30) {
            return 0;
        }
        out_name[i++] = (char)toupper(c);
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s == ':') s++;
    while (*s == ' ' || *s == '\t') s++;
    if (*s != '\0' || i == 0) {
        out_name[0] = '\0';
        return 0;
    }
    out_name[i] = '\0';
    return 1;
}

int mount_check_drive_status(const char *drive_name, ULONG *out_unit_num) {
    char norm[32];
    struct HDFDevBase *db;
    struct DosList *dl, *found;

    if (out_unit_num) *out_unit_num = 0xFFFFFFFFUL;
    if (!mount_normalize_drive_name(drive_name, norm, sizeof(norm))) {
        return 2;
    }

    db = hdfdev_get_or_install(0, NULL, 0);
    if (db) {
        struct MinNode *n;
        ObtainSemaphore(&db->lock);
        for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
            struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
            if (u->active && str_ieq(u->drive_name, norm)) {
                if (out_unit_num) *out_unit_num = u->unit_num;
                ReleaseSemaphore(&db->lock);
                return 1;
            }
        }
        ReleaseSemaphore(&db->lock);
    }

    dl = LockDosList(LDF_ALL | LDF_READ);
    found = FindDosEntry(dl, (STRPTR)norm, LDF_ALL);
    UnLockDosList(LDF_ALL | LDF_READ);

    return found ? 2 : 0;
}

int mount_find_free_drive_name(const char *prefix, char *out_name, unsigned int out_size) {
    const char *pfx = (prefix && *prefix) ? prefix : "HDF";
    unsigned int idx;
    char cand[32];

    for (idx = 0; idx < 64; idx++) {
        snprintf(cand, sizeof(cand), "%s%u", pfx, idx);
        if (mount_check_drive_status(cand, NULL) == 0) {
            return mount_normalize_drive_name(cand, out_name, out_size);
        }
    }
    return 0;
}

/* Query DosList for the live volume name and open-lock status of a mounted device */
static void query_live_volume_state(const char *drive_name,
                                    char *vol_out, unsigned int vol_sz,
                                    UBYTE *has_locks_out) {
    struct DosList *dl, *dev, *vol;
    struct MsgPort *handler_task = NULL;

    if (vol_out && vol_sz > 0) vol_out[0] = '\0';
    if (has_locks_out) *has_locks_out = 0;

    dl = LockDosList(LDF_DEVICES | LDF_VOLUMES | LDF_READ);
    dev = FindDosEntry(dl, (STRPTR)drive_name, LDF_DEVICES);
    if (dev) {
        handler_task = dev->dol_Task;
    }
    if (handler_task) {
        vol = dl;
        while ((vol = NextDosEntry(vol, LDF_VOLUMES)) != NULL) {
            if (vol->dol_Task == handler_task) {
                if (vol_out && vol_sz > 0) {
                    bstr_to_cstr(vol->dol_Name, vol_out, vol_sz);
                }
                if (has_locks_out && vol->dol_misc.dol_volume.dol_LockList != 0) {
                    *has_locks_out = 1;
                }
                break;
            }
        }
    }
    UnLockDosList(LDF_DEVICES | LDF_VOLUMES | LDF_READ);
}

int mount_list_drives(MountedDriveInfo *out_list, int max_entries) {
    struct HDFDevBase *db;
    struct MinNode *n;
    int count = 0, i;

    if (!out_list || max_entries <= 0) return 0;

    db = hdfdev_get_or_install(0, NULL, 0);
    if (!db) return 0;

    ObtainSemaphore(&db->lock);
    for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL && count < max_entries; n = n->mln_Succ) {
        struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
        if (u->active && u->drive_name[0] != '\0') {
            MountedDriveInfo *m = &out_list[count++];
            memset(m, 0, sizeof(*m));
            m->unit_num       = u->unit_num;
            m->size_bytes     = (u->high_byte > u->low_byte) ? (u->high_byte - u->low_byte) : u->virtual_size;
            m->dos_type       = u->dos_type;
            m->container_type = u->container_type;
            m->read_only      = u->read_only;
            m->is_rdb         = u->is_rdb;
            m->rdb_part_index = u->rdb_part_index;
            snprintf(m->drive_name, sizeof(m->drive_name), "%s", u->drive_name);
            snprintf(m->file_path,  sizeof(m->file_path),  "%s", u->file_path);
        }
    }
    ReleaseSemaphore(&db->lock);

    /* Enrich with live volume names and lock state outside db->lock to avoid lock-order issues */
    for (i = 0; i < count; i++) {
        query_live_volume_state(out_list[i].drive_name,
                                out_list[i].volume_name,
                                sizeof(out_list[i].volume_name),
                                &out_list[i].has_open_locks);
        if (out_list[i].volume_name[0] == '\0') {
            snprintf(out_list[i].volume_name, sizeof(out_list[i].volume_name), "NDOS");
        }
    }

    return count;
}

static int file_exists_quiet(const char *path) {
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR old_win = me->pr_WindowPtr;
    BPTR lk;
    me->pr_WindowPtr = (APTR)-1;
    lk = Lock((STRPTR)path, SHARED_LOCK);
    me->pr_WindowPtr = old_win;
    if (lk) {
        UnLock(lk);
        return 1;
    }
    return 0;
}

/* Resolve filesystem handler via FileSystem.resource, ROM FFS, embedded RDB LSEG, or L: */
static int configure_filesys_handler(struct DeviceNode *dn,
                                     const HDFImageInfo *info,
                                     ULONG dos_type,
                                     char *err_buf,
                                     unsigned int err_size) {
    struct FileSysResource *fsr;
    const struct FileSysEntry *best_fse = NULL;

    dn->dn_StackSize = 8192;
    dn->dn_Priority  = 10;

    /* 1. Check FileSystem.resource for registered ROM/RDB filesystems */
    fsr = (struct FileSysResource *)OpenResource((STRPTR)FSRNAME);
    if (fsr) {
        struct Node *fn;
        Forbid();
        for (fn = fsr->fsr_FileSysEntries.lh_Head; fn->ln_Succ != NULL; fn = fn->ln_Succ) {
            const struct FileSysEntry *fse = (const struct FileSysEntry *)fn;
            if (fse->fse_DosType == dos_type) {
                if (!best_fse || fse->fse_Version > best_fse->fse_Version) {
                    best_fse = fse;
                }
            }
        }
        if (best_fse) {
            ULONG pf = best_fse->fse_PatchFlags;
            if (pf & 0x001UL) dn->dn_Type      = best_fse->fse_Type;
            if (pf & 0x002UL) dn->dn_Task      = (struct MsgPort *)best_fse->fse_Task;
            if (pf & 0x004UL) dn->dn_Lock      = best_fse->fse_Lock;
            if (pf & 0x008UL) dn->dn_Handler   = best_fse->fse_Handler;
            if (pf & 0x010UL) dn->dn_StackSize = (best_fse->fse_StackSize >= 4096) ? best_fse->fse_StackSize : 8192;
            if (pf & 0x020UL) dn->dn_Priority  = best_fse->fse_Priority;
            if (pf & 0x040UL) dn->dn_Startup   = best_fse->fse_Startup;
            if (pf & 0x080UL) dn->dn_SegList   = best_fse->fse_SegList;
            if (pf & 0x100UL) dn->dn_GlobalVec = best_fse->fse_GlobalVec;
        }
        Permit();
        if (best_fse) {
            return 1;
        }
    }

    /* 2. Check embedded RDB FSHD/LSEG blocks if this is an RDB hardfile/VHD */
    if (info->format == HDF_FMT_RDB && info->has_custom_fs) {
        LONG gv = -1;
        ULONG stk = 8192;
        LONG seg = hdf_load_rdb_filesys(info, dos_type, &gv, &stk);
        if (seg) {
            dn->dn_SegList   = (BPTR)seg;
            dn->dn_GlobalVec = (BPTR)gv;
            dn->dn_StackSize = stk;
            return 1;
        }
    }

    /* 3. Standard AmigaOS OFS/FFS (DOS\0 .. DOS\7) */
    if ((dos_type & 0xFFFFFF00UL) == 0x444F5300UL) {
        if ((dos_type & 0xFFUL) >= 6 && file_exists_quiet("L:FastFileSystem")) {
            BSTR h = alloc_public_bstr("L:FastFileSystem");
            if (h) {
                dn->dn_Handler   = h;
                dn->dn_GlobalVec = (BPTR)-1;
            }
        }
        /* Kickstart 2.04+ ROM filesystem handles DOS\0..DOS\5 directly when dn_SegList==0 && dn_Handler==0 */
        return 1;
    }

    /* 4. Check L: for popular 3rd-party filesystems (SFS, PFS3, FAT95) */
    {
        const char *candidates[4] = { NULL, NULL, NULL, NULL };
        ULONG hi3 = dos_type & 0xFFFFFF00UL;
        int i;

        if (hi3 == 0x53465300UL) {
            candidates[0] = "L:SmartFilesystem";
        } else if (hi3 == 0x50465300UL || hi3 == 0x50445300UL) {
            candidates[0] = "L:pfs3aio";
            candidates[1] = "L:pfs3";
            candidates[2] = "L:pfs3ds";
        } else if (hi3 == 0x46415400UL || hi3 == 0x4D534400UL) {
            candidates[0] = "L:fat95";
            candidates[1] = "L:CrossDOSFileSystem";
        }

        for (i = 0; i < 4 && candidates[i]; i++) {
            if (file_exists_quiet(candidates[i])) {
                BSTR h = alloc_public_bstr(candidates[i]);
                if (!h) {
                    if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Out of memory");
                    return 0;
                }
                dn->dn_Handler   = h;
                dn->dn_GlobalVec = (BPTR)-1;
                dn->dn_StackSize = 16384;
                return 1;
            }
        }
    }

    {
        char dt_str[32];
        hdf_format_dostype(dos_type, dt_str, sizeof(dt_str));
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size,
                     "Filesystem %s not found in ROM, RDB, or L:", dt_str);
        }
    }
    return 0;
}

static int send_ctrl_cmd(UWORD cmd, ULONG offset_arg, APTR data_ptr, ULONG data_len,
                         ULONG *actual_out, BYTE *err_out) {
    struct HDFDevBase *db;
    struct MsgPort *port;
    struct IOStdReq *ior;

    db = hdfdev_get_or_install(0, NULL, 0);
    if (!db || !db->server_port) return 0;

    port = CreateMsgPort();
    if (!port) return 0;

    ior = (struct IOStdReq *)CreateIORequest(port, sizeof(struct IOStdReq));
    if (!ior) {
        DeleteMsgPort(port);
        return 0;
    }

    ior->io_Message.mn_Node.ln_Type = NT_MESSAGE;
    ior->io_Message.mn_ReplyPort    = port;
    ior->io_Message.mn_Length       = sizeof(struct IOStdReq);
    ior->io_Device  = &db->dev;
    ior->io_Unit    = NULL;
    ior->io_Command = cmd;
    ior->io_Flags   = 0;
    ior->io_Error   = 0;
    ior->io_Actual  = 0;
    ior->io_Offset  = offset_arg;
    ior->io_Data    = data_ptr;
    ior->io_Length  = data_len;

    PutMsg(db->server_port, &ior->io_Message);
    WaitPort(port);
    (void)GetMsg(port);

    if (actual_out) *actual_out = ior->io_Actual;
    if (err_out)    *err_out    = ior->io_Error;

    DeleteIORequest((struct IORequest *)ior);
    DeleteMsgPort(port);
    return 1;
}

int mount_assign_hdf(const HDFImageInfo *info,
                     int part_index,
                     const char *drive_name,
                     int read_only,
                     ULONG override_dostype,
                     char *actual_drive_out,
                     unsigned int actual_drive_size,
                     char *err_buf,
                     unsigned int err_size) {
    char norm_drive[32];
    struct HDFDevBase *db;
    const HDFPartInfo *pi;
    struct Library *ExpansionBase;
    struct HDFAttachReq areq;
    ULONG unit_num = 0;
    BYTE io_err = 0;
    ULONG dos_type;
    ULONG cyl_bytes;
    ULONG parm_pkt[22];
    struct DeviceNode *dn;

    if (err_buf && err_size > 0) err_buf[0] = '\0';
    if (!info || part_index < 0 || part_index >= (int)info->num_parts) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Invalid partition index");
        return 0;
    }

    pi = &info->parts[part_index];

    if (drive_name && *drive_name) {
        if (!mount_normalize_drive_name(drive_name, norm_drive, sizeof(norm_drive))) {
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Invalid AmigaDOS drive name '%s'", drive_name);
            return 0;
        }
    } else {
        if (!mount_find_free_drive_name("HDF", norm_drive, sizeof(norm_drive))) {
            if (err_buf && err_size > 0) snprintf(err_buf, err_size, "No free HDFx: drive names available");
            return 0;
        }
    }

    /* Check for existing device / volume / assign conflict */
    {
        int st = mount_check_drive_status(norm_drive, NULL);
        if (st == 1) {
            if (err_buf && err_size > 0) {
                snprintf(err_buf, err_size, "Drive %s: is already assigned by HDFMount (Unassign or Swap first)", norm_drive);
            }
            return 0;
        }
        if (st == 2) {
            if (err_buf && err_size > 0) {
                snprintf(err_buf, err_size, "Name '%s:' is already used by AmigaOS", norm_drive);
            }
            return 0;
        }
    }

    /* Ensure resident hdfmount.device is installed in memory */
    db = hdfdev_get_or_install(1, err_buf, err_size);
    if (!db) {
        return 0;
    }

    ExpansionBase = OpenLibrary((STRPTR)EXPANSIONNAME, 36);
    if (!ExpansionBase) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Cannot open expansion.library V36+");
        return 0;
    }

    dos_type  = override_dostype ? override_dostype : pi->dos_type;
    cyl_bytes = pi->surfaces * pi->blocks_per_track * pi->phys_block_size;

    memset(&areq, 0, sizeof(areq));
    snprintf(areq.file_path,  sizeof(areq.file_path),  "%s", info->file_path);
    snprintf(areq.drive_name, sizeof(areq.drive_name), "%s", norm_drive);
    areq.block_size         = info->dev_block_size;
    areq.cylinders          = info->dev_cylinders;
    areq.heads              = info->dev_heads;
    areq.sectors            = info->dev_sectors;
    areq.total_blocks       = info->dev_total_blocks;
    areq.virtual_size       = info->virtual_size;
    areq.virtual_sectors512 = info->virtual_sec512;
    areq.low_byte           = pi->low_cyl * cyl_bytes;
    areq.high_byte          = (pi->high_cyl + 1UL) * cyl_bytes;
    areq.dos_type           = dos_type;
    areq.read_only          = (read_only || info->host_read_only) ? 1 : 0;
    areq.is_rdb             = (info->format == HDF_FMT_RDB) ? 1 : 0;
    areq.container_type     = info->container_type;
    areq.rdb_part_index     = (UWORD)part_index;
    areq.vhd_bat_offset     = info->vhd_bat_offset;
    areq.vhd_max_bat        = info->vhd_max_bat;
    areq.vhd_block_size     = info->vhd_block_size;

    if (!send_ctrl_cmd(HDFCMD_ATTACH, 0, &areq, sizeof(areq), &unit_num, &io_err) || io_err != 0) {
        CloseLibrary(ExpansionBase);
        if (err_buf && err_size > 0) {
            if (io_err == TDERR_DriveInUse) {
                snprintf(err_buf, err_size, "This HDF partition is already mounted writable on another drive");
            } else {
                snprintf(err_buf, err_size, "Failed attaching HDF file (err %d, DOS %ld)", (int)io_err, (long)areq.dos_err);
            }
        }
        return 0;
    }

    memset(parm_pkt, 0, sizeof(parm_pkt));
    parm_pkt[0]                 = (ULONG)norm_drive;
    parm_pkt[1]                 = (ULONG)HDFDEV_NAME;
    parm_pkt[2]                 = unit_num;
    parm_pkt[3]                 = 0;
    parm_pkt[4 + DE_TABLESIZE]  = 16; /* Includes up to DE_DOSTYPE */
    parm_pkt[4 + DE_SIZEBLOCK]  = pi->phys_block_size / 4UL;
    parm_pkt[4 + DE_SECORG]     = 0;
    parm_pkt[4 + DE_NUMHEADS]   = pi->surfaces;
    parm_pkt[4 + DE_SECSPERBLK] = pi->secs_per_block ? pi->secs_per_block : 1UL;
    parm_pkt[4 + DE_BLKSPERTRACK] = pi->blocks_per_track;
    parm_pkt[4 + DE_RESERVEDBLKS] = pi->reserved;
    parm_pkt[4 + DE_PREFAC]     = pi->prealloc;
    parm_pkt[4 + DE_INTERLEAVE] = pi->interleave;
    parm_pkt[4 + DE_LOWCYL]     = pi->low_cyl;
    parm_pkt[4 + DE_UPPERCYL]   = pi->high_cyl;
    parm_pkt[4 + DE_NUMBUFFERS] = pi->num_buffers ? pi->num_buffers : 30UL;
    parm_pkt[4 + DE_BUFMEMTYPE] = pi->buf_mem_type ? pi->buf_mem_type : MEMF_PUBLIC;
    parm_pkt[4 + DE_MAXTRANSFER] = pi->max_transfer ? pi->max_transfer : 0x00FFFFFFUL;
    parm_pkt[4 + DE_MASK]       = pi->mask ? pi->mask : 0xFFFFFFFEUL;
    parm_pkt[4 + DE_BOOTPRI]    = (ULONG)pi->boot_pri;
    parm_pkt[4 + DE_DOSTYPE]    = dos_type;

    dn = MakeDosNode(parm_pkt);
    if (!dn) {
        (void)send_ctrl_cmd(HDFCMD_DETACH, unit_num, NULL, 0, NULL, NULL);
        CloseLibrary(ExpansionBase);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "MakeDosNode() failed (out of memory)");
        return 0;
    }

    if (!configure_filesys_handler(dn, info, dos_type, err_buf, err_size)) {
        (void)send_ctrl_cmd(HDFCMD_DETACH, unit_num, NULL, 0, NULL, NULL);
        CloseLibrary(ExpansionBase);
        return 0;
    }

    /* Record DeviceNode pointer on our unit */
    {
        struct MinNode *n;
        ObtainSemaphore(&db->lock);
        for (n = db->unit_list.mlh_Head; n->mln_Succ != NULL; n = n->mln_Succ) {
            struct HDFUnit *u = (struct HDFUnit *)((UBYTE *)n - (ULONG)(&((struct HDFUnit *)0)->list_node));
            if (u->unit_num == unit_num) {
                u->dos_node = dn;
                break;
            }
        }
        ReleaseSemaphore(&db->lock);
    }

    if (!AddDosNode(0, ADNF_STARTPROC, dn)) {
        (void)send_ctrl_cmd(HDFCMD_DETACH, unit_num, NULL, 0, NULL, NULL);
        CloseLibrary(ExpansionBase);
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "AddDosNode() failed for %s:", norm_drive);
        return 0;
    }

    CloseLibrary(ExpansionBase);

    /* Trigger immediate handler mount quietly so volume icon appears on Workbench */
    {
        char dev_colon[36];
        struct Process *me = (struct Process *)FindTask(NULL);
        APTR old_win = me->pr_WindowPtr;
        BPTR lk;

        snprintf(dev_colon, sizeof(dev_colon), "%s:", norm_drive);
        me->pr_WindowPtr = (APTR)-1;
        lk = Lock((STRPTR)dev_colon, SHARED_LOCK);
        if (lk) {
            UnLock(lk);
        }
        me->pr_WindowPtr = old_win;
    }

    if (actual_drive_out && actual_drive_size > 0) {
        snprintf(actual_drive_out, actual_drive_size, "%s", norm_drive);
    }
    return 1;
}

int mount_unassign_drive(const char *drive_name,
                         int force,
                         char *err_buf,
                         unsigned int err_size) {
    char norm_drive[32];
    char vol_name[36];
    UBYTE has_locks = 0;
    ULONG unit_num = 0xFFFFFFFFUL;
    int status;
    struct DosList *dl, *dev;
    struct MsgPort *handler_port = NULL;
    struct Process *me = (struct Process *)FindTask(NULL);
    APTR old_win;

    if (err_buf && err_size > 0) err_buf[0] = '\0';

    if (!mount_normalize_drive_name(drive_name, norm_drive, sizeof(norm_drive))) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Invalid drive name '%s'", drive_name ? drive_name : "");
        return 0;
    }

    status = mount_check_drive_status(norm_drive, &unit_num);
    if (status == 0) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Drive %s: is not currently assigned", norm_drive);
        return 0;
    }
    if (status == 2 || unit_num == 0xFFFFFFFFUL) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size, "Refusing to unassign '%s:' because it was not mounted by HDFMount", norm_drive);
        }
        return 0;
    }

    query_live_volume_state(norm_drive, vol_name, sizeof(vol_name), &has_locks);
    if (has_locks && !force) {
        if (err_buf && err_size > 0) {
            snprintf(err_buf, err_size,
                     "%s: ('%s') has open files or Workbench windows. Close them first or Force Unassign.",
                     norm_drive, vol_name[0] ? vol_name : norm_drive);
        }
        return 0;
    }

    /* Locate handler message port */
    dl = LockDosList(LDF_DEVICES | LDF_READ);
    dev = FindDosEntry(dl, (STRPTR)norm_drive, LDF_DEVICES);
    if (dev) {
        handler_port = dev->dol_Task;
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);

    old_win = me->pr_WindowPtr;
    me->pr_WindowPtr = (APTR)-1;

    /* 1. Flush dirty buffers and inhibit filesystem before detaching backing HDF */
    if (handler_port) {
        (void)DoPkt0(handler_port, ACTION_FLUSH);
        (void)DoPkt1(handler_port, ACTION_INHIBIT, DOSTRUE);
    }

    /* 2. Detach & close the HDF file inside hdfmount.server (sets TD_CHANGESTATE = 1) */
    (void)send_ctrl_cmd(HDFCMD_DETACH, unit_num, NULL, 0, NULL, NULL);

    /* 3. Uninhibit so FFS observes empty drive and removes its volume icon from Workbench,
     *    then send ACTION_DIE for modern handlers (OS 3.1.4/3.2, PFS3, SFS) */
    if (handler_port) {
        (void)DoPkt1(handler_port, ACTION_INHIBIT, DOSFALSE);
        (void)DoPkt0(handler_port, ACTION_DIE);
        Delay(2);
    }

    /* 4. Remove the DOS device entry (e.g. "HDF0") from DosList so the drive name is freed */
    dl = LockDosList(LDF_DEVICES | LDF_WRITE);
    dev = FindDosEntry(dl, (STRPTR)norm_drive, LDF_DEVICES);
    if (dev) {
        (void)RemDosEntry(dev);
    }
    UnLockDosList(LDF_DEVICES | LDF_WRITE);

    me->pr_WindowPtr = old_win;
    return 1;
}

int mount_unassign_all(int force, char *err_buf, unsigned int err_size) {
    MountedDriveInfo *list;
    int count, i, done = 0;

    if (err_buf && err_size > 0) err_buf[0] = '\0';
    list = (MountedDriveInfo *)AllocMem(MAX_MOUNTED_DRIVES * sizeof(MountedDriveInfo), MEMF_ANY | MEMF_CLEAR);
    if (!list) {
        if (err_buf && err_size > 0) snprintf(err_buf, err_size, "Out of memory");
        return -1;
    }

    count = mount_list_drives(list, MAX_MOUNTED_DRIVES);
    for (i = 0; i < count; i++) {
        if (!mount_unassign_drive(list[i].drive_name, force, err_buf, err_size)) {
            FreeMem(list, MAX_MOUNTED_DRIVES * sizeof(MountedDriveInfo));
            return -1;
        }
        done++;
    }
    FreeMem(list, MAX_MOUNTED_DRIVES * sizeof(MountedDriveInfo));
    return done;
}
