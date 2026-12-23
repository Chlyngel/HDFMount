#ifndef MOUNTER_H
#define MOUNTER_H

#include <exec/types.h>
#include "hdf_inspect.h"

#define MAX_MOUNTED_DRIVES 32

typedef struct {
    ULONG unit_num;
    char  drive_name[32];    /* Without ':', e.g. "HDF0" */
    char  volume_name[36];   /* Active volume name from DosList, or "NDOS" */
    char  file_path[256];
    ULONG size_bytes;
    ULONG dos_type;
    UBYTE container_type;    /* HDF_CONT_RAW / VHD_FIXED / VHD_DYNAMIC */
    UBYTE read_only;
    UBYTE is_rdb;
    UWORD rdb_part_index;
    UBYTE has_open_locks;    /* 1 if volume currently has open files/locks */
} MountedDriveInfo;

/* Normalize a drive name ("hdf0:" -> "HDF0"). Returns 1 if valid AmigaDOS device name. */
int mount_normalize_drive_name(const char *input, char *out_name, unsigned int out_size);

/* Pick the next unused drive name ("HDF0", "HDF1", ...). Returns 1 on success. */
int mount_find_free_drive_name(const char *prefix, char *out_name, unsigned int out_size);

/* Check whether drive_name is currently mounted:
 * Returns 0 = free, 1 = mounted by HDFMount, 2 = in use by another AmigaOS device/volume/assign. */
int mount_check_drive_status(const char *drive_name, ULONG *out_unit_num);

/* List all currently active HDFMount drives. Returns count (0..max_entries). */
int mount_list_drives(MountedDriveInfo *out_list, int max_entries);

/* Mount a specific partition (part_index, typically 0) from inspected HDF info as drive_name.
 * If drive_name is NULL or empty, automatically picks the next free HDFx name.
 * Writes actual drive name (without ':') to actual_drive_out if non-NULL.
 * Returns 1 on success, 0 on failure (with human-readable reason in err_buf). */
int mount_assign_hdf(const HDFImageInfo *info,
                     int part_index,
                     const char *drive_name,
                     int read_only,
                     ULONG override_dostype,
                     char *actual_drive_out,
                     unsigned int actual_drive_size,
                     char *err_buf,
                     unsigned int err_size);

/* Unassign / unmount an active HDFMount drive (e.g. "HDF0" or "HDF0:").
 * If force == 0, refuses cleanly when open files/locks exist on the volume.
 * Returns 1 on success, 0 on failure. */
int mount_unassign_drive(const char *drive_name,
                         int force,
                         char *err_buf,
                         unsigned int err_size);

/* Unassign all active HDFMount drives. Returns number of drives unassigned, or -1 on error. */
int mount_unassign_all(int force, char *err_buf, unsigned int err_size);

#endif /* MOUNTER_H */
