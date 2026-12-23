#ifndef HDF_INSPECT_H
#define HDF_INSPECT_H

#include <exec/types.h>
#include "hdfdev.h"

#define MAX_RDB_PARTITIONS 16

typedef enum {
    HDF_FMT_UNKNOWN = 0,
    HDF_FMT_SINGLE  = 1,   /* Single-partition HDF / VHD / ADF */
    HDF_FMT_RDB     = 2,   /* Rigid Disk Block (RDSK) partitioned HDF / VHD */
    HDF_FMT_RAW     = 3    /* Blank / unformatted HDF / VHD ready to mount & format */
} HDFFormatType;

typedef struct {
    char  drive_name[32];    /* Suggested drive name from RDB (e.g. "DH0") */
    char  volume_name[36];   /* Detected AmigaDOS RootBlock volume name if OFS/FFS */
    ULONG block_size;        /* Logical filesystem block size in bytes */
    ULONG phys_block_size;   /* Physical sector size in bytes */
    ULONG secs_per_block;    /* Physical sectors per filesystem block */
    ULONG surfaces;          /* Heads */
    ULONG blocks_per_track;  /* Sectors per track */
    ULONG reserved;          /* Reserved blocks (usually 2) */
    ULONG prealloc;
    ULONG interleave;
    ULONG low_cyl;
    ULONG high_cyl;
    ULONG num_buffers;
    ULONG buf_mem_type;
    ULONG max_transfer;
    ULONG mask;
    LONG  boot_pri;
    ULONG dos_type;          /* e.g. 0x444F5301 = DOS\1 */
    ULONG size_bytes;        /* Partition size in bytes */
    UBYTE bootable;
    UBYTE nomount;
    UBYTE has_volume_name;
    UBYTE root_valid;
} HDFPartInfo;

typedef struct {
    char          file_path[256];
    ULONG         file_size;        /* Physical file size on host filesystem */
    ULONG         virtual_size;     /* Virtual disk size in bytes (differs for VHD!) */
    ULONG         virtual_sec512;   /* Virtual disk size in 512-byte sectors */
    UBYTE         container_type;   /* HDF_CONT_RAW / HDF_CONT_VHD_FIXED / HDF_CONT_VHD_DYNAMIC */
    HDFFormatType format;
    UBYTE         host_read_only;   /* 1 if file or host volume is write-protected */
    UBYTE         has_custom_fs;    /* 1 if RDB contains FSHD/LSEG filesystem blocks */
    UWORD         num_parts;        /* 1 for SINGLE/RAW, 1..MAX_RDB_PARTITIONS for RDB */

    /* Dynamic VHD container metadata (0 if RAW or Fixed VHD) */
    ULONG         vhd_bat_offset;
    ULONG         vhd_max_bat;
    ULONG         vhd_block_size;
    UWORD         vhd_chs_cyls;
    UBYTE         vhd_chs_heads;
    UBYTE         vhd_chs_secs;

    /* Whole-image physical geometry exposed by hdfmount.device */
    ULONG         dev_block_size;
    ULONG         dev_cylinders;
    ULONG         dev_heads;
    ULONG         dev_sectors;
    ULONG         dev_total_blocks;

    /* RDB disk vendor/product if format == HDF_FMT_RDB */
    char          rdb_vendor[12];
    char          rdb_product[20];

    HDFPartInfo   parts[MAX_RDB_PARTITIONS];
} HDFImageInfo;

/* Inspect an HDF / VHD (Fixed or Dynamic) / RDB / ADF file and populate out_info. */
int hdf_inspect_file(const char *path, HDFImageInfo *out_info, char *err_buf, unsigned int err_size);

/* Human-readable container label ("HDF", "Fixed VHD", "Dynamic VHD"). */
const char *hdf_container_label(UBYTE container_type);

/* Format DosType (e.g. 0x444F5303 -> "DOS\\3 (FFS Intl)") into buf. */
void hdf_format_dostype(ULONG dos_type, char *buf, unsigned int buf_size);

/* Format byte size into human-readable string (e.g. "32.0 MB", "880 KB"). */
void hdf_format_size(ULONG bytes, char *buf, unsigned int buf_size);

/* Try loading an embedded RDB filesystem SegList for dos_type from an RDB HDF/VHD file. */
LONG hdf_load_rdb_filesys(const HDFImageInfo *info, ULONG dos_type, LONG *out_globvec, ULONG *out_stack);

#endif /* HDF_INSPECT_H */
