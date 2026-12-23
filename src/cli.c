/*
 * cli.c - AmigaShell / CLI interface for HDFMount
 */

#include "cli.h"
#include "gui.h"
#include "hdfdev.h"
#include "hdf_inspect.h"
#include "mounter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include <dos/dos.h>

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int str_iprefix(const char *s, const char *pfx) {
    while (*pfx) {
        if (toupper((unsigned char)*s) != toupper((unsigned char)*pfx)) return 0;
        s++;
        pfx++;
    }
    return 1;
}

static void print_help(void) {
    printf("HDFMount " HDFMOUNT_VERSION " (" HDFMOUNT_DATE ") - AmigaOS HDF & VHD Drive Mounter\n\n");
    printf("Usage:\n");
    printf("  HDFMount                                      Open Workbench GUI\n");
    printf("  HDFMount GUI [image.hdf|image.vhd]            Open Workbench GUI with image\n");
    printf("  HDFMount [MOUNT] <image.hdf|vhd> [DRIVE:] [RO] [PART=n|ALL]\n");
    printf("                                                Assign HDF/VHD as an AmigaOS drive\n");
    printf("  HDFMount SWAP <DRIVE:> <new.hdf|vhd> [RO] [PART=n]\n");
    printf("                                                Unassign DRIVE: and assign new image\n");
    printf("  HDFMount UNASSIGN <DRIVE:|ALL> [FORCE]        Unassign drive (alias: UNMOUNT)\n");
    printf("  HDFMount LIST                                 List assigned drives (alias: STATUS)\n");
    printf("  HDFMount INFO <image.hdf|image.vhd>           Inspect HDF/VHD geometry & partitions\n");
    printf("  HDFMount HELP                                 Show this help\n");
}

static int cmd_list(void) {
    MountedDriveInfo *list;
    int count, i;

    list = (MountedDriveInfo *)calloc(MAX_MOUNTED_DRIVES, sizeof(MountedDriveInfo));
    if (!list) {
        printf("HDFMount: out of memory\n");
        return RETURN_FAIL;
    }
    count = mount_list_drives(list, MAX_MOUNTED_DRIVES);

    if (count == 0) {
        printf("No HDF or VHD drives are currently assigned.\n");
        free(list);
        return RETURN_OK;
    }

    printf("%-6s %-16s %-9s %-4s %-11s %s\n",
           "Drive", "Volume", "Size", "Mode", "Format", "Image File");
    printf("------ ---------------- --------- ---- ----------- ------------------------\n");
    for (i = 0; i < count; i++) {
        char sz[20], drv_col[36];
        hdf_format_size(list[i].size_bytes, sz, sizeof(sz));
        snprintf(drv_col, sizeof(drv_col), "%s:", list[i].drive_name);
        printf("%-6s %-16.16s %-9s %-4s %-11s %s\n",
               drv_col,
               list[i].volume_name,
               sz,
               list[i].read_only ? "RO" : "RW",
               hdf_container_label(list[i].container_type),
               list[i].file_path);
    }
    free(list);
    return RETURN_OK;
}

static int cmd_info(const char *path) {
    HDFImageInfo *info;
    char err[160], vsz[24], fsz[24], dt_str[32];
    int i;

    info = (HDFImageInfo *)calloc(1, sizeof(HDFImageInfo));
    if (!info) {
        printf("HDFMount: out of memory\n");
        return RETURN_FAIL;
    }

    if (!hdf_inspect_file(path, info, err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        free(info);
        return RETURN_ERROR;
    }

    hdf_format_size(info->virtual_size, vsz, sizeof(vsz));
    hdf_format_size(info->file_size,    fsz, sizeof(fsz));

    printf("Image File   : %s\n", info->file_path);
    printf("Container    : %s\n", hdf_container_label(info->container_type));
    printf("Virtual Size : %s (%lu bytes)\n", vsz, (unsigned long)info->virtual_size);
    if (info->container_type != HDF_CONT_RAW) {
        printf("File On Disk : %s (%lu bytes)\n", fsz, (unsigned long)info->file_size);
    }
    if (info->container_type == HDF_CONT_VHD_DYNAMIC) {
        printf("Dynamic VHD  : %lu BAT entries, %lu KB block size\n",
               (unsigned long)info->vhd_max_bat,
               (unsigned long)(info->vhd_block_size / 1024UL));
    }
    printf("Layout       : %s\n",
           (info->format == HDF_FMT_RDB)    ? "Rigid Disk Block (RDB / RDSK)" :
           (info->format == HDF_FMT_SINGLE) ? "Single-Partition Image" :
                                              "Raw / Unformatted Image");
    printf("Geometry     : %lu cyls x %lu heads x %lu secs, %lu B/sec (%lu blocks)\n",
           (unsigned long)info->dev_cylinders,
           (unsigned long)info->dev_heads,
           (unsigned long)info->dev_sectors,
           (unsigned long)info->dev_block_size,
           (unsigned long)info->dev_total_blocks);
    if (info->format == HDF_FMT_RDB && (info->rdb_vendor[0] || info->rdb_product[0])) {
        printf("RDB Disk ID  : %s %s\n", info->rdb_vendor, info->rdb_product);
    }
    printf("Host Access  : %s\n", info->host_read_only ? "Read-Only (write-protected)" : "Read/Write");

    printf("\nPartitions (%u):\n", (unsigned int)info->num_parts);
    for (i = 0; i < (int)info->num_parts; i++) {
        const HDFPartInfo *p = &info->parts[i];
        char psz[24];
        hdf_format_size(p->size_bytes, psz, sizeof(psz));
        hdf_format_dostype(p->dos_type, dt_str, sizeof(dt_str));
        printf("  [%d] %-6s  %9s  %-18s  Cyls %lu..%lu  BS %lu  Vol: %s\n",
               i,
               p->drive_name,
               psz,
               dt_str,
               (unsigned long)p->low_cyl,
               (unsigned long)p->high_cyl,
               (unsigned long)p->block_size,
               p->has_volume_name ? p->volume_name : (p->root_valid ? "(unnamed)" : "(unformatted/custom)"));
    }

    free(info);
    return RETURN_OK;
}

static int parse_mount_options(int start_idx, int argc, char **argv,
                               const char **drive_out, int *ro_out, int *part_out) {
    int i;
    *drive_out = NULL;
    *ro_out    = 0;
    *part_out  = 0;

    for (i = start_idx; i < argc; i++) {
        const char *a = argv[i];
        if (str_ieq(a, "RO") || str_ieq(a, "READONLY") || str_ieq(a, "--ro")) {
            *ro_out = 1;
        } else if (str_ieq(a, "RW") || str_ieq(a, "READWRITE")) {
            *ro_out = 0;
        } else if (str_iprefix(a, "PART=")) {
            const char *v = a + 5;
            if (str_ieq(v, "ALL")) {
                *part_out = -1;
            } else {
                *part_out = atoi(v);
            }
        } else if (str_iprefix(a, "DRIVE=")) {
            *drive_out = a + 6;
        } else if (!*drive_out) {
            *drive_out = a;
        } else {
            printf("HDFMount: unexpected argument '%s'\n", a);
            return 0;
        }
    }
    return 1;
}

static int cmd_mount(const char *file_path, const char *drive_arg, int ro, int part_sel) {
    HDFImageInfo *info;
    char err[160], assigned[32], sz[24];

    info = (HDFImageInfo *)calloc(1, sizeof(HDFImageInfo));
    if (!info) {
        printf("HDFMount: out of memory\n");
        return RETURN_FAIL;
    }

    if (!hdf_inspect_file(file_path, info, err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        free(info);
        return RETURN_ERROR;
    }

    if (info->format == HDF_FMT_RDB && part_sel < 0) {
        int p, ok_cnt = 0;
        for (p = 0; p < (int)info->num_parts; p++) {
            const char *pref = (mount_check_drive_status(info->parts[p].drive_name, NULL) == 0)
                               ? info->parts[p].drive_name : NULL;
            if (!mount_assign_hdf(info, p, pref, ro, 0, assigned, sizeof(assigned), err, sizeof(err))) {
                printf("HDFMount: partition %d (%s) failed: %s\n", p, info->parts[p].drive_name, err);
                free(info);
                return (ok_cnt > 0) ? RETURN_WARN : RETURN_ERROR;
            }
            hdf_format_size(info->parts[p].size_bytes, sz, sizeof(sz));
            printf("Assigned %s [part %d] -> %s: (%s, %s%s%s)\n",
                   info->file_path, p, assigned, sz,
                   hdf_container_label(info->container_type),
                   info->parts[p].has_volume_name ? ", Volume: " : "",
                   info->parts[p].has_volume_name ? info->parts[p].volume_name : "");
            ok_cnt++;
        }
        free(info);
        return RETURN_OK;
    }

    if (part_sel < 0 || part_sel >= (int)info->num_parts) {
        printf("HDFMount: partition index %d out of range (0..%u)\n",
               part_sel, (unsigned int)(info->num_parts - 1));
        free(info);
        return RETURN_ERROR;
    }

    if (!mount_assign_hdf(info, part_sel, drive_arg, ro, 0,
                          assigned, sizeof(assigned), err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        free(info);
        return RETURN_ERROR;
    }

    hdf_format_size(info->parts[part_sel].size_bytes, sz, sizeof(sz));
    printf("Assigned %s -> %s: (%s, %s, %s%s%s)\n",
           info->file_path,
           assigned,
           sz,
           (ro || info->host_read_only) ? "Read-Only" : "Read/Write",
           hdf_container_label(info->container_type),
           info->parts[part_sel].has_volume_name ? ", Volume: " : "",
           info->parts[part_sel].has_volume_name ? info->parts[part_sel].volume_name : "");
    free(info);
    return RETURN_OK;
}

static int cmd_unmount(const char *target, int force) {
    char err[160];

    if (str_ieq(target, "ALL")) {
        int n = mount_unassign_all(force, err, sizeof(err));
        if (n < 0) {
            printf("HDFMount: %s\n", err);
            return RETURN_ERROR;
        }
        printf("Unassigned %d drive(s).\n", n);
        return RETURN_OK;
    }

    if (!mount_unassign_drive(target, force, err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        return RETURN_ERROR;
    }

    {
        char norm[32];
        mount_normalize_drive_name(target, norm, sizeof(norm));
        printf("Unassigned %s:\n", norm);
    }
    return RETURN_OK;
}

static int cmd_swap(const char *drive_arg, const char *new_file, int ro, int part_sel) {
    HDFImageInfo *info;
    char norm_drv[32], assigned[32], err[160];
    int st;

    if (!mount_normalize_drive_name(drive_arg, norm_drv, sizeof(norm_drv))) {
        printf("HDFMount: invalid drive name '%s'\n", drive_arg);
        return RETURN_ERROR;
    }

    info = (HDFImageInfo *)calloc(1, sizeof(HDFImageInfo));
    if (!info) {
        printf("HDFMount: out of memory\n");
        return RETURN_FAIL;
    }

    if (!hdf_inspect_file(new_file, info, err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        free(info);
        return RETURN_ERROR;
    }

    if (part_sel < 0 || part_sel >= (int)info->num_parts) {
        printf("HDFMount: invalid partition index %d\n", part_sel);
        free(info);
        return RETURN_ERROR;
    }

    st = mount_check_drive_status(norm_drv, NULL);
    if (st == 1) {
        if (!mount_unassign_drive(norm_drv, 0, err, sizeof(err))) {
            printf("HDFMount: %s\n", err);
            free(info);
            return RETURN_ERROR;
        }
    } else if (st == 2) {
        printf("HDFMount: '%s:' is in use by AmigaOS and cannot be replaced\n", norm_drv);
        free(info);
        return RETURN_ERROR;
    }

    if (!mount_assign_hdf(info, part_sel, norm_drv, ro, 0,
                          assigned, sizeof(assigned), err, sizeof(err))) {
        printf("HDFMount: %s\n", err);
        free(info);
        return RETURN_ERROR;
    }

    printf("Swapped %s: -> %s (%s)\n",
           assigned, info->file_path, hdf_container_label(info->container_type));
    free(info);
    return RETURN_OK;
}

int cli_run(int argc, char **argv) {
    const char *cmd;

    /* No CLI arguments -> launch Workbench GadTools GUI */
    if (argc <= 1) {
        return gui_run(NULL, NULL, 0);
    }

    cmd = argv[1];

    if (str_ieq(cmd, "HELP") || str_ieq(cmd, "?") || str_ieq(cmd, "-h") || str_ieq(cmd, "--help")) {
        print_help();
        return RETURN_OK;
    }

    if (str_ieq(cmd, "GUI")) {
        const char *init_file = (argc >= 3) ? argv[2] : NULL;
        return gui_run(init_file, NULL, 0);
    }

    if (str_ieq(cmd, "LIST") || str_ieq(cmd, "STATUS")) {
        return cmd_list();
    }

    if (str_ieq(cmd, "INFO") || str_ieq(cmd, "INSPECT")) {
        if (argc < 3) {
            printf("Usage: HDFMount INFO <image.hdf|image.vhd>\n");
            return RETURN_WARN;
        }
        return cmd_info(argv[2]);
    }

    if (str_ieq(cmd, "UNASSIGN") || str_ieq(cmd, "UNMOUNT") ||
        str_ieq(cmd, "DISMOUNT") || str_ieq(cmd, "EJECT")) {
        int force = (argc >= 4 && (str_ieq(argv[3], "FORCE") || str_ieq(argv[3], "--force"))) ? 1 : 0;
        if (argc < 3) {
            printf("Usage: HDFMount UNASSIGN <DRIVE:|ALL> [FORCE]\n");
            return RETURN_WARN;
        }
        return cmd_unmount(argv[2], force);
    }

    if (str_ieq(cmd, "SWAP") || str_ieq(cmd, "CHANGE")) {
        const char *dummy_drv = NULL;
        int ro = 0, part = 0;
        if (argc < 4) {
            printf("Usage: HDFMount SWAP <DRIVE:> <new.hdf|vhd> [RO] [PART=n]\n");
            return RETURN_WARN;
        }
        if (!parse_mount_options(4, argc, argv, &dummy_drv, &ro, &part)) {
            return RETURN_WARN;
        }
        return cmd_swap(argv[2], argv[3], ro, (part < 0) ? 0 : part);
    }

    if (str_ieq(cmd, "MOUNT") || str_ieq(cmd, "ASSIGN")) {
        const char *drv = NULL;
        int ro = 0, part = 0;
        if (argc < 3) {
            printf("Usage: HDFMount MOUNT <image.hdf|vhd> [DRIVE:] [RO] [PART=n|ALL]\n");
            return RETURN_WARN;
        }
        if (!parse_mount_options(3, argc, argv, &drv, &ro, &part)) {
            return RETURN_WARN;
        }
        return cmd_mount(argv[2], drv, ro, part);
    }

    /* Direct shorthand: HDFMount <image.hdf|image.vhd> [DRIVE:] [RO] [PART=n|ALL] */
    {
        const char *drv = NULL;
        int ro = 0, part = 0;
        if (!parse_mount_options(2, argc, argv, &drv, &ro, &part)) {
            return RETURN_WARN;
        }
        return cmd_mount(cmd, drv, ro, part);
    }
}
