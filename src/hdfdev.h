#ifndef HDFDEV_H
#define HDFDEV_H

#include <exec/types.h>
#include <exec/nodes.h>
#include <exec/lists.h>
#include <exec/ports.h>
#include <exec/libraries.h>
#include <exec/devices.h>
#include <exec/io.h>
#include <exec/semaphores.h>
#include <exec/interrupts.h>
#include <dos/dos.h>
#include <dos/dosextens.h>

#define HDFMOUNT_VERSION     "1.1"
#define HDFMOUNT_DATE        "23.12.2026"

#define HDFDEV_NAME          "hdfmount.device"
#define HDFDEV_SERVER_NAME   "hdfmount.server"
#define HDFDEV_MAGIC         0x4844464DUL  /* 'HDFM' */
#define HDFDEV_API_VERSION   2UL

/* Backing image container format */
#define HDF_CONT_RAW         0U   /* Flat HDF / RDB / ADF raw disk image */
#define HDF_CONT_VHD_FIXED   1U   /* Microsoft VHD Fixed hard disk (Disk Type 2) */
#define HDF_CONT_VHD_DYNAMIC 2U   /* Microsoft VHD Dynamic/sparse hard disk (Disk Type 3) */

/* Custom driver control commands sent via IOStdReq to server_port */
#define HDFCMD_ATTACH        0x7F01U
#define HDFCMD_DETACH        0x7F02U

/* Parameters passed in io_Data for HDFCMD_ATTACH */
struct HDFAttachReq {
    char  file_path[256];
    char  drive_name[32];     /* DOS device name without colon, e.g. "HDF0" */
    ULONG block_size;         /* Physical sector size in bytes (512..4096) */
    ULONG cylinders;          /* Total physical cylinders of backing image */
    ULONG heads;              /* Surfaces */
    ULONG sectors;            /* Blocks per track */
    ULONG total_blocks;       /* Total physical blocks (in block_size units) */
    ULONG virtual_size;       /* Virtual disk byte size (<= 4GB, or 0xFFFFFFFF if >=4GB) */
    ULONG virtual_sectors512; /* Virtual disk size in 512-byte sectors */
    ULONG low_byte;           /* Partition start byte (for overlap checks) */
    ULONG high_byte;          /* Partition end byte exclusive (0 = full 4GB) */
    ULONG dos_type;           /* Filesystem DosType (e.g. 0x444F5301) */
    UBYTE read_only;          /* 1 = write-protected, 0 = read-write */
    UBYTE is_rdb;             /* 1 = RDB partition, 0 = single-partition image */
    UBYTE container_type;     /* HDF_CONT_RAW / HDF_CONT_VHD_FIXED / HDF_CONT_VHD_DYNAMIC */
    UBYTE pad0;
    UWORD rdb_part_index;     /* Partition index if RDB */
    UWORD pad1;

    /* Dynamic VHD metadata (used when container_type == HDF_CONT_VHD_DYNAMIC) */
    ULONG vhd_bat_offset;     /* File byte offset of BAT */
    ULONG vhd_max_bat;        /* Number of 32-bit BAT entries */
    ULONG vhd_block_size;     /* VHD sparse data block size in bytes (typically 2MB) */

    LONG  dos_err;            /* Out: IoErr() on failure */
};

/* Per-unit state managed by resident hdfmount.device */
struct HDFUnit {
    struct Unit       unit;           /* Embedded Exec Unit (MsgPort + OpenCnt) */
    struct MinNode    list_node;      /* Linked into HDFDevBase.unit_list */
    ULONG             unit_num;       /* Exec unit number (0, 1, 2, ...) */

    UBYTE             active;         /* 1 = image currently attached, 0 = detached */
    UBYTE             read_only;      /* 1 = write-protected */
    UBYTE             motor;          /* Emulated TD_MOTOR state */
    UBYTE             is_rdb;         /* 1 = RDB partition */
    UBYTE             container_type; /* HDF_CONT_RAW / VHD_FIXED / VHD_DYNAMIC */
    UBYTE             pad_u0;
    UWORD             rdb_part_index;

    ULONG             change_num;     /* Incremented on every attach/detach */
    ULONG             block_size;     /* Bytes per sector (default 512) */
    ULONG             cylinders;
    ULONG             heads;
    ULONG             sectors;
    ULONG             total_blocks;
    ULONG             file_size;      /* Physical backing file size in bytes */
    ULONG             virtual_size;   /* Virtual disk capacity in bytes */
    ULONG             virtual_sec512; /* Virtual disk capacity in 512-byte sectors */
    ULONG             low_byte;       /* Partition start byte for lock checks */
    ULONG             high_byte;      /* Partition end byte */
    ULONG             dos_type;

    /* Dynamic VHD runtime state */
    ULONG             vhd_bat_offset;
    ULONG             vhd_max_bat;
    ULONG             vhd_block_size;
    ULONG             vhd_sec_per_blk;
    ULONG             vhd_bmap_bytes; /* Padded to 512-byte sector boundary */
    ULONG             vhd_bat_alloc;
    ULONG            *vhd_bat;        /* Big-endian/native M68K 32-bit sector offsets */
    UBYTE            *vhd_bmap_cache; /* Cached sector bitmap for vhd_cached_blk */
    ULONG             vhd_cached_blk; /* Currently cached BAT block index, or 0xFFFFFFFF */
    UBYTE             vhd_footer[512];/* Preserved 512-byte "conectix" footer for appending blocks */

    BPTR              fh;             /* Opened by hdfmount.server Process */
    BPTR              file_lock;      /* Shared lock for SameLock() detection */
    ULONG             cur_pos;        /* Cached file cursor position */
    UBYTE             pos_valid;      /* 1 if cur_pos matches Seek() position */
    UBYTE             pad0[3];

    struct List       change_ints;    /* Pending TD_ADDCHANGEINT IORequests */
    struct Interrupt *legacy_rem_int; /* Legacy TD_REMOVE interrupt pointer */

    struct DeviceNode *dos_node;      /* Associated DOS DeviceNode */
    char              drive_name[32]; /* Assigned drive name without ':', e.g. "HDF0" */
    char              file_path[256]; /* Full AmigaDOS path to HDF/VHD file */
};

/* Resident Exec Device Base (allocated via MakeLibrary in MEMF_PUBLIC) */
struct HDFDevBase {
    struct Device          dev;
    ULONG                  magic;         /* HDFDEV_MAGIC */
    ULONG                  api_version;   /* HDFDEV_API_VERSION */
    struct ExecBase       *sys_base;
    struct DosLibrary     *dos_base;
    struct Process        *server_proc;
    struct MsgPort        *server_port;
    struct Task           *init_task;
    ULONG                  init_sigmask;
    BYTE                   init_ok;
    UBYTE                  pad[3];
    struct SignalSemaphore lock;          /* Protects unit_list */
    struct MinList         unit_list;     /* Linked list of HDFUnit.list_node */
    ULONG                  next_unit_num;
};

#endif /* HDFDEV_H */
