# HDFMount

A standalone Motorola 68000 **AmigaOS executable** for choosing, assigning (mounting), unassigning (unmounting), and swapping **`.hdf`** and **`.vhd`** disk image files as drives in AmigaOS — with both a native **Workbench GadTools GUI** and an **AmigaShell CLI**.

## Key Features

- **Zero External Dependencies** — Embeds and dynamically installs its own resident Exec block device (`hdfmount.device` + `hdfmount.server` background DOS process) in `MEMF_PUBLIC` memory. No external `diskimage.device` or `filedisk.device` installation in `DEVS:` is needed.
- **Full `.hdf` and `.vhd` Support**:
  - **Single-Partition HDF & VHD** (`DOS\0`–`DOS\7` OFS/FFS/Intl/DirCache/LNFS, `SFS\0`/`SFS\2`, `PFS\3`/`PDS\3`, plus `.adf` images and unformatted/raw images ready to Format in Workbench).
  - **Rigid Disk Block (RDB / `RDSK`) Partitioned HDF & VHD** — Automatically detects all partitions inside an RDB hardfile/VHD, shows volume names, lets you mount an individual partition or all partitions at once, and can even load embedded RDB `FSHD`/`LSEG` filesystems.
  - **Microsoft Fixed VHD (Disk Type 2)** & **Dynamic / Sparse VHD (Disk Type 3)** — Full native read and write support, including on-demand crash-safe sparse block allocation for Dynamic VHDs and footer write-protection for Fixed VHDs.
- **Unassign & Choose a New Image Anytime** — Flushes buffers, inhibits the filesystem, detaches and closes the backing `.hdf`/`.vhd` file so it is unlocked on disk, removes the volume icon from Workbench and the device entry from `DosList`, and lets you immediately assign a new `.hdf` or `.vhd` (even of a completely different size or format) to the same or a new drive name without rebooting.
- **Persistent Across GUI Close** — Mounted drives stay active in AmigaOS after closing the `HDFMount` window; re-opening `HDFMount` automatically lists all active drives so you can unassign or swap them later.
- **Broad Amiga Compatibility** — Compiled for stock **68000** (`-m68000 -noixemul`), runs on Kickstart 2.04+ / AmigaOS 2.0, 2.1, 3.0, 3.1, 3.1.4, 3.2, and 3.9, and adapts its window layout automatically to 640×200 NTSC, 640×256 PAL, and RTG screens.

## Deliverables

- `HDFMount.lha` — Ready-to-extract Amiga LhA archive (`-lh5-`) containing `HDFMount` and `HDFMount.info` (`lha x HDFMount.lha`).
- `HDFMount` — Stripped 68000 AmigaOS Hunk executable (`$VER: HDFMount 1.1`).
- `HDFMount.info` — Classic 4-color AmigaOS 2.0/3.x Workbench Tool icon (`WBTOOL`, 32 KB stack, optional `DRIVE=`, `FILE=`, `READONLY=` ToolTypes).

## Installation on Amiga / Amiberry / WinUAE / Real Hardware

Copy `HDFMount` and `HDFMount.info` to any Amiga drawer (for example `SYS:Tools/` or `SYS:Utilities/`).

## Workbench GUI Usage

1. Double-click **`HDFMount`** on Workbench (or run `HDFMount` with no arguments from AmigaShell).
2. Click **`Choose HDF/VHD...`** to pick any `.hdf` or `.vhd` (or `.rdb`/`.adf`/`.img`) file via the standard ASL File Requester.
3. Inspect the detected format, virtual size, filesystem `DosType`, and volume name in the **`Info:`** bar:
   - If the image is a multi-partition RDB `.hdf` or `.vhd`, click **`Cycle Part`** to select a specific partition or **All RDB partitions**.
   - Adjust **`Drive:`** (defaults to `HDF0`, or click **`Next Free`**) and **`Mode:`** (`Read/Write` or `Read-Only`).
4. Click **`Assign / Mount`** — the drive immediately mounts in AmigaOS and its disk icon appears on Workbench.
5. **To unassign or choose a new HDF/VHD**:
   - Select the active drive in **`Assigned HDF / VHD Drives:`** and click **`Unassign`** to remove the drive and unlock the image file, then choose a new file and click **`Assign / Mount`**; **or**
   - Click **`Swap / New...`** to pick a new `.hdf`/`.vhd` file and atomically unassign the old image and assign the new one to that same drive in one step.

## AmigaShell / CLI Usage

```text
HDFMount                                      Open Workbench GUI
HDFMount GUI [image.hdf|image.vhd]            Open Workbench GUI with image preloaded
HDFMount [MOUNT] <image.hdf|vhd> [DRIVE:] [RO] [PART=n|ALL]
                                              Assign HDF/VHD as an AmigaOS drive
HDFMount SWAP <DRIVE:> <new.hdf|vhd> [RO] [PART=n]
                                              Unassign DRIVE: and assign a new image
HDFMount UNASSIGN <DRIVE:|ALL> [FORCE]        Unassign drive (alias: UNMOUNT)
HDFMount LIST                                 List assigned drives (alias: STATUS)
HDFMount INFO <image.hdf|image.vhd>           Inspect HDF/VHD geometry & partitions
HDFMount HELP                                 Show CLI help
```

### CLI Examples

```text
HDFMount DH1:Images/Games.hdf HDF0:
HDFMount DH1:Images/PiStorm.vhd PART=ALL
HDFMount LIST
HDFMount SWAP HDF0: DH1:Images/Demos.vhd
HDFMount UNASSIGN HDF0:
HDFMount INFO DH1:Images/Workbench.vhd
```

## Building & Testing from Source

```sh
make clean && make
make test
```
