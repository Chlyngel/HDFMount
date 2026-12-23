/*
 * gui.c - Native AmigaOS 2.04+/3.x GadTools & ASL GUI for HDFMount
 *
 * Allows choosing HDF and VHD (Fixed or Dynamic) disk images, inspecting
 * partitions/volumes, assigning them as AmigaOS drives, unassigning active
 * drives, and swapping/choosing new HDF or VHD files on the fly.
 */

#include "gui.h"
#include "hdfdev.h"
#include "hdf_inspect.h"
#include "mounter.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include <exec/types.h>
#include <exec/lists.h>
#include <exec/nodes.h>
#include <dos/dos.h>
#include <intuition/intuition.h>
#include <intuition/gadgetclass.h>
#include <graphics/text.h>
#include <libraries/gadtools.h>
#include <libraries/asl.h>

#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/gadtools.h>
#include <proto/asl.h>
#include <proto/graphics.h>

struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase       *GfxBase       = NULL;
struct Library       *GadToolsBase  = NULL;
struct Library       *AslBase       = NULL;

/* Gadget IDs */
enum {
    GID_DRIVES_LIST = 1,
    GID_FILE_STR,
    GID_BROWSE_BTN,
    GID_INFO_TEXT,
    GID_DRIVE_STR,
    GID_NEXT_BTN,
    GID_PART_BTN,
    GID_MODE_CYC,
    GID_MOUNT_BTN,
    GID_SWAP_BTN,
    GID_UNMOUNT_BTN,
    GID_UNMOUNT_ALL_BTN,
    GID_REFRESH_BTN,
    GID_QUIT_BTN,
    GID_STATUS_TEXT
};

/* Menu Item IDs */
enum {
    MID_CHOOSE = 1,
    MID_INSPECT,
    MID_REFRESH,
    MID_ABOUT,
    MID_QUIT,
    MID_ASSIGN,
    MID_SWAP,
    MID_UNASSIGN,
    MID_UNASSIGN_ALL,
    MID_NEXT_FREE,
    MID_FS_AUTO,
    MID_FS_FFS,
    MID_FS_FFS_INTL,
    MID_FS_OFS
};

typedef struct {
    struct Node node;
    char        label[128];
} DriveListRow;

typedef struct {
    struct Screen *screen;
    APTR           vi;
    struct Window *win;
    struct Gadget *glist;
    struct Menu   *menu;

    struct Gadget *gad_list;
    struct Gadget *gad_file;
    struct Gadget *gad_info;
    struct Gadget *gad_drive;
    struct Gadget *gad_part;
    struct Gadget *gad_mode;
    struct Gadget *gad_unmount;
    struct Gadget *gad_swap;
    struct Gadget *gad_status;

    struct List      drive_rows_list;
    DriveListRow     drive_rows[MAX_MOUNTED_DRIVES + 1];
    MountedDriveInfo mounted[MAX_MOUNTED_DRIVES];
    int              mounted_count;
    int              selected_mounted;

    HDFImageInfo     cur_info;
    int              has_valid_info;
    int              selected_part;    /* 0..num_parts-1, or -1 for ALL RDB partitions */
    int              read_only_mode;   /* 0 = RW, 1 = RO */
    ULONG            raw_fs_override;  /* 0 = Auto, or explicit DosType for raw images */

    char             cur_file[256];
    char             cur_drive[32];
    char             part_btn_label[32];
    char             info_disp[192];
    char             status_disp[192];
    char             last_dir[192];
    char             last_file[64];
} GuiState;

static struct TextAttr g_topaz8 = {
    (STRPTR)"topaz.font", 8, FS_NORMAL, FPF_ROMFONT
};

static STRPTR g_mode_labels[] = {
    (STRPTR)"Read/Write",
    (STRPTR)"Read-Only",
    NULL
};

static struct NewMenu g_menus[] = {
    { NM_TITLE, (STRPTR)"Project",                  NULL,        0, 0, NULL },
    { NM_ITEM,  (STRPTR)"Choose HDF/VHD...",        (STRPTR)"O", 0, 0, (APTR)MID_CHOOSE },
    { NM_ITEM,  (STRPTR)"Inspect Current Image",    (STRPTR)"I", 0, 0, (APTR)MID_INSPECT },
    { NM_ITEM,  (STRPTR)"Refresh Mounted Drives",   (STRPTR)"R", 0, 0, (APTR)MID_REFRESH },
    { NM_ITEM,  NM_BARLABEL,                        NULL,        0, 0, NULL },
    { NM_ITEM,  (STRPTR)"About HDFMount...",        NULL,        0, 0, (APTR)MID_ABOUT },
    { NM_ITEM,  (STRPTR)"Quit",                     (STRPTR)"Q", 0, 0, (APTR)MID_QUIT },

    { NM_TITLE, (STRPTR)"Drive",                    NULL,        0, 0, NULL },
    { NM_ITEM,  (STRPTR)"Assign / Mount Image",     (STRPTR)"M", 0, 0, (APTR)MID_ASSIGN },
    { NM_ITEM,  (STRPTR)"Swap Image on Selected...",(STRPTR)"S", 0, 0, (APTR)MID_SWAP },
    { NM_ITEM,  (STRPTR)"Unassign Selected Drive",  (STRPTR)"U", 0, 0, (APTR)MID_UNASSIGN },
    { NM_ITEM,  (STRPTR)"Unassign All Drives",      NULL,        0, 0, (APTR)MID_UNASSIGN_ALL },
    { NM_ITEM,  NM_BARLABEL,                        NULL,        0, 0, NULL },
    { NM_ITEM,  (STRPTR)"Pick Next Free Drive",     (STRPTR)"N", 0, 0, (APTR)MID_NEXT_FREE },

    { NM_TITLE, (STRPTR)"Raw FS",                   NULL,        0, 0, NULL },
    { NM_ITEM,  (STRPTR)"Auto / Detected",          NULL, CHECKIT | CHECKED, ~1L, (APTR)MID_FS_AUTO },
    { NM_ITEM,  (STRPTR)"FFS (DOS\\1)",             NULL, CHECKIT,           ~2L, (APTR)MID_FS_FFS },
    { NM_ITEM,  (STRPTR)"FFS Intl (DOS\\3)",        NULL, CHECKIT,           ~4L, (APTR)MID_FS_FFS_INTL },
    { NM_ITEM,  (STRPTR)"OFS (DOS\\0)",             NULL, CHECKIT,           ~8L, (APTR)MID_FS_OFS },

    { NM_END,   NULL,                               NULL,        0, 0, NULL }
};

static void gui_init_list(struct List *l) {
    l->lh_Head     = (struct Node *)&l->lh_Tail;
    l->lh_Tail     = NULL;
    l->lh_TailPred = (struct Node *)&l->lh_Head;
}

static const char *basename_of(const char *path) {
    const char *p1 = strrchr(path, '/');
    const char *p2 = strrchr(path, ':');
    const char *best = p1;
    if (p2 && (!best || p2 > best)) best = p2;
    return best ? (best + 1) : path;
}

static void split_dir_file(const char *full, char *dir_out, size_t dir_sz, char *file_out, size_t file_sz) {
    const char *base = basename_of(full);
    size_t dlen = (size_t)(base - full);
    if (dlen >= dir_sz) dlen = dir_sz - 1;
    memcpy(dir_out, full, dlen);
    dir_out[dlen] = '\0';
    snprintf(file_out, file_sz, "%s", base);
}

static LONG show_requester(struct Window *win, const char *title, const char * gadgets, const char *fmt, ...) {
    char body[384];
    va_list ap;
    struct EasyStruct es;

    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    es.es_StructSize   = sizeof(struct EasyStruct);
    es.es_Flags        = 0;
    es.es_Title        = (STRPTR)title;
    es.es_TextFormat   = (STRPTR)body;
    es.es_GadgetFormat = (STRPTR)gadgets;

    return EasyRequestArgs(win, &es, NULL, NULL);
}

static void set_status(GuiState *app, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(app->status_disp, sizeof(app->status_disp), fmt, ap);
    va_end(ap);

    if (app->win && app->gad_status) {
        GT_SetGadgetAttrs(app->gad_status, app->win, NULL,
                          GTTX_Text, (ULONG)app->status_disp,
                          TAG_DONE);
    }
}

static void set_info_text(GuiState *app, const char *text) {
    snprintf(app->info_disp, sizeof(app->info_disp), "%s", text);
    if (app->win && app->gad_info) {
        GT_SetGadgetAttrs(app->gad_info, app->win, NULL,
                          GTTX_Text, (ULONG)app->info_disp,
                          TAG_DONE);
    }
}

static void sync_string_gadgets(GuiState *app) {
    if (app->gad_file && app->gad_file->SpecialInfo) {
        struct StringInfo *si = (struct StringInfo *)app->gad_file->SpecialInfo;
        if (si->Buffer) {
            snprintf(app->cur_file, sizeof(app->cur_file), "%s", (const char *)si->Buffer);
        }
    }
    if (app->gad_drive && app->gad_drive->SpecialInfo) {
        struct StringInfo *si = (struct StringInfo *)app->gad_drive->SpecialInfo;
        if (si->Buffer) {
            snprintf(app->cur_drive, sizeof(app->cur_drive), "%s", (const char *)si->Buffer);
        }
    }
}

static void update_info_display_from_cur(GuiState *app) {
    char virt_sz[24], phys_sz[24], dt_str[32];
    const char *cont;

    if (!app->has_valid_info) {
        set_info_text(app, "Choose an .hdf or .vhd image file to inspect & assign");
        return;
    }

    cont = hdf_container_label(app->cur_info.container_type);
    hdf_format_size(app->cur_info.virtual_size, virt_sz, sizeof(virt_sz));

    if (app->cur_info.format == HDF_FMT_RDB) {
        if (app->selected_part < 0) {
            char summary[128];
            snprintf(summary, sizeof(summary),
                     "%s (RDB) | %s | All %u partitions selected",
                     cont, virt_sz, (unsigned int)app->cur_info.num_parts);
            set_info_text(app, summary);
        } else {
            const HDFPartInfo *pi = &app->cur_info.parts[app->selected_part];
            char p_sz[24], summary[128];
            hdf_format_size(pi->size_bytes, p_sz, sizeof(p_sz));
            hdf_format_dostype(pi->dos_type, dt_str, sizeof(dt_str));
            snprintf(summary, sizeof(summary),
                     "%s (RDB %d/%u: %s) | %s | %s | Vol: \"%s\"",
                     cont,
                     app->selected_part + 1,
                     (unsigned int)app->cur_info.num_parts,
                     pi->drive_name,
                     p_sz,
                     dt_str,
                     pi->has_volume_name ? pi->volume_name : (pi->root_valid ? "" : "Unformatted/Custom"));
            set_info_text(app, summary);
        }
    } else {
        const HDFPartInfo *pi = &app->cur_info.parts[0];
        char summary[160];
        hdf_format_dostype(pi->dos_type, dt_str, sizeof(dt_str));

        if (app->cur_info.container_type == HDF_CONT_VHD_DYNAMIC) {
            hdf_format_size(app->cur_info.file_size, phys_sz, sizeof(phys_sz));
            snprintf(summary, sizeof(summary),
                     "%s | %s (%s file) | %s | %s",
                     cont, virt_sz, phys_sz,
                     (app->cur_info.format == HDF_FMT_RAW) ? "Raw/Unformatted" : dt_str,
                     pi->has_volume_name ? pi->volume_name :
                     (app->cur_info.format == HDF_FMT_RAW ? "Ready to Format" : "Single Part"));
        } else {
            snprintf(summary, sizeof(summary),
                     "%s (%s) | %s | %s | Vol: \"%s\"",
                     cont,
                     (app->cur_info.format == HDF_FMT_RAW) ? "Raw" : "Single",
                     virt_sz,
                     (app->cur_info.format == HDF_FMT_RAW) ? "Unformatted" : dt_str,
                     pi->has_volume_name ? pi->volume_name :
                     (app->cur_info.format == HDF_FMT_RAW ? "Mount & Format" : "N/A"));
        }
        set_info_text(app, summary);
    }
}

static void refresh_mounted_list(GuiState *app, const char *select_drive) {
    int i;

    if (app->win && app->gad_list) {
        GT_SetGadgetAttrs(app->gad_list, app->win, NULL, GTLV_Labels, ~0UL, TAG_DONE);
    }

    gui_init_list(&app->drive_rows_list);
    app->mounted_count = mount_list_drives(app->mounted, MAX_MOUNTED_DRIVES);

    if (app->mounted_count == 0) {
        DriveListRow *r = &app->drive_rows[0];
        snprintf(r->label, sizeof(r->label), "(No HDF or VHD drives currently assigned)");
        r->node.ln_Name = r->label;
        r->node.ln_Type = NT_USER;
        r->node.ln_Pri  = 0;
        r->node.ln_Succ = (struct Node *)&app->drive_rows_list.lh_Tail;
        r->node.ln_Pred = app->drive_rows_list.lh_TailPred;
        app->drive_rows_list.lh_TailPred->ln_Succ = &r->node;
        app->drive_rows_list.lh_TailPred          = &r->node;
        app->selected_mounted = -1;
    } else {
        int new_sel = app->selected_mounted;
        if (select_drive && *select_drive) {
            for (i = 0; i < app->mounted_count; i++) {
                if (strcasecmp(app->mounted[i].drive_name, select_drive) == 0) {
                    new_sel = i;
                    break;
                }
            }
        }
        if (new_sel < 0 || new_sel >= app->mounted_count) {
            new_sel = 0;
        }
        app->selected_mounted = new_sel;

        for (i = 0; i < app->mounted_count; i++) {
            const MountedDriveInfo *m = &app->mounted[i];
            DriveListRow *r = &app->drive_rows[i];
            char sz[20];
            const char *short_cont = (m->container_type == HDF_CONT_VHD_DYNAMIC) ? "DynVHD" :
                                     (m->container_type == HDF_CONT_VHD_FIXED)   ? "FixVHD" : "HDF";
            hdf_format_size(m->size_bytes, sz, sizeof(sz));
            snprintf(r->label, sizeof(r->label),
                     "%-5s: [%-12.12s] %8s  %s  %-6s  %s",
                     m->drive_name,
                     m->volume_name,
                     sz,
                     m->read_only ? "RO" : "RW",
                     short_cont,
                     basename_of(m->file_path));
            r->node.ln_Name = r->label;
            r->node.ln_Type = NT_USER;
            r->node.ln_Pri  = 0;

            r->node.ln_Succ = (struct Node *)&app->drive_rows_list.lh_Tail;
            r->node.ln_Pred = app->drive_rows_list.lh_TailPred;
            app->drive_rows_list.lh_TailPred->ln_Succ = &r->node;
            app->drive_rows_list.lh_TailPred          = &r->node;
        }
    }

    if (app->win && app->gad_list) {
        GT_SetGadgetAttrs(app->gad_list, app->win, NULL,
                          GTLV_Labels, (ULONG)&app->drive_rows_list,
                          GTLV_Selected, (ULONG)((app->selected_mounted >= 0) ? app->selected_mounted : 0),
                          TAG_DONE);
    }
    if (app->win && app->gad_unmount) {
        GT_SetGadgetAttrs(app->gad_unmount, app->win, NULL,
                          GA_Disabled, (app->mounted_count == 0) ? TRUE : FALSE,
                          TAG_DONE);
    }
    if (app->win && app->gad_swap) {
        GT_SetGadgetAttrs(app->gad_swap, app->win, NULL,
                          GA_Disabled, (app->mounted_count == 0) ? TRUE : FALSE,
                          TAG_DONE);
    }
}

static void inspect_current_path(GuiState *app, const char *path) {
    char err[128];

    snprintf(app->cur_file, sizeof(app->cur_file), "%s", path ? path : "");
    if (app->win && app->gad_file) {
        GT_SetGadgetAttrs(app->gad_file, app->win, NULL,
                          GTST_String, (ULONG)app->cur_file,
                          TAG_DONE);
    }

    if (!path || !*path) {
        app->has_valid_info = 0;
        app->selected_part  = 0;
        update_info_display_from_cur(app);
        return;
    }

    split_dir_file(path, app->last_dir, sizeof(app->last_dir), app->last_file, sizeof(app->last_file));

    if (!hdf_inspect_file(path, &app->cur_info, err, sizeof(err))) {
        app->has_valid_info = 0;
        set_info_text(app, err);
        set_status(app, "Inspect failed: %s", err);
        return;
    }

    /* Update canonical path */
    snprintf(app->cur_file, sizeof(app->cur_file), "%s", app->cur_info.file_path);
    if (app->win && app->gad_file) {
        GT_SetGadgetAttrs(app->gad_file, app->win, NULL,
                          GTST_String, (ULONG)app->cur_file,
                          TAG_DONE);
    }

    app->has_valid_info = 1;
    app->selected_part  = 0;

    if (app->cur_info.host_read_only && !app->read_only_mode) {
        app->read_only_mode = 1;
        if (app->win && app->gad_mode) {
            GT_SetGadgetAttrs(app->gad_mode, app->win, NULL, GTCY_Active, 1, TAG_DONE);
        }
    }

    update_info_display_from_cur(app);
    set_status(app, "Loaded %s: %s (%u partition%s)",
               hdf_container_label(app->cur_info.container_type),
               basename_of(app->cur_info.file_path),
               (unsigned int)app->cur_info.num_parts,
               (app->cur_info.num_parts == 1) ? "" : "s");
}

static int ask_asl_image_file(GuiState *app, const char *hail_title, char *out_path, size_t out_sz) {
    struct FileRequester *fr;
    int chosen = 0;

    if (!AslBase) {
        AslBase = OpenLibrary((STRPTR)AslName, 36);
    }
    if (!AslBase) {
        set_status(app, "asl.library not available — type path into Image field");
        return 0;
    }

    fr = (struct FileRequester *)AllocAslRequestTags(
        ASL_FileRequest,
        ASLFR_Window,        (ULONG)app->win,
        ASLFR_TitleText,     (ULONG)hail_title,
        ASLFR_InitialDrawer, (ULONG)app->last_dir,
        ASLFR_InitialFile,   (ULONG)app->last_file,
        ASLFR_InitialPattern,(ULONG)"#?.(hdf|vhd|rdb|rdisk|adf|img)",
        ASLFR_DoPatterns,    TRUE,
        ASLFR_RejectIcons,   TRUE,
        TAG_DONE);

    if (!fr) {
        set_status(app, "Could not open ASL file requester");
        return 0;
    }

    if (AslRequest(fr, NULL)) {
        out_path[0] = '\0';
        if (fr->fr_Drawer && fr->fr_Drawer[0]) {
            snprintf(out_path, out_sz, "%s", (const char *)fr->fr_Drawer);
            snprintf(app->last_dir, sizeof(app->last_dir), "%s", (const char *)fr->fr_Drawer);
        }
        if (fr->fr_File && fr->fr_File[0]) {
            AddPart((STRPTR)out_path, (STRPTR)fr->fr_File, (LONG)out_sz);
            snprintf(app->last_file, sizeof(app->last_file), "%s", (const char *)fr->fr_File);
            chosen = 1;
        }
    }

    FreeAslRequest(fr);
    return chosen;
}

static void action_pick_next_free_drive(GuiState *app) {
    char next_drv[32];
    if (mount_find_free_drive_name("HDF", next_drv, sizeof(next_drv))) {
        snprintf(app->cur_drive, sizeof(app->cur_drive), "%s", next_drv);
        if (app->win && app->gad_drive) {
            GT_SetGadgetAttrs(app->gad_drive, app->win, NULL,
                              GTST_String, (ULONG)app->cur_drive,
                              TAG_DONE);
        }
        set_status(app, "Next available drive name: %s:", app->cur_drive);
    } else {
        set_status(app, "No free HDFx: drive names found");
    }
}

static void action_cycle_partition(GuiState *app) {
    if (!app->has_valid_info) {
        set_status(app, "Choose an HDF or VHD file first");
        return;
    }
    if (app->cur_info.format != HDF_FMT_RDB || app->cur_info.num_parts <= 1) {
        set_status(app, "Image has a single partition");
        return;
    }

    if (app->selected_part >= 0 && app->selected_part + 1 < (int)app->cur_info.num_parts) {
        app->selected_part++;
    } else if (app->selected_part >= 0) {
        app->selected_part = -1; /* All partitions */
    } else {
        app->selected_part = 0;
    }

    update_info_display_from_cur(app);
    if (app->selected_part < 0) {
        set_status(app, "Selected ALL %u RDB partitions (will assign sequential drives)",
                   (unsigned int)app->cur_info.num_parts);
    } else {
        set_status(app, "Selected RDB partition %d/%u (%s)",
                   app->selected_part + 1,
                   (unsigned int)app->cur_info.num_parts,
                   app->cur_info.parts[app->selected_part].drive_name);
    }
}

static int perform_unassign_with_prompt(GuiState *app, const char *drive_name) {
    char err[160];
    if (mount_unassign_drive(drive_name, 0, err, sizeof(err))) {
        return 1;
    }

    /* Check if failure was due to open locks and offer Force Unassign */
    if (strstr(err, "open files") != NULL) {
        LONG choice = show_requester(app->win, "HDFMount - Drive In Use",
                                     "Force Unassign|Cancel",
                                     "%s\n\nForce unassigning while files are open may lose unsaved changes.",
                                     err);
        if (choice == 1) {
            if (mount_unassign_drive(drive_name, 1, err, sizeof(err))) {
                return 1;
            }
        } else {
            set_status(app, "Unassign cancelled for %s:", drive_name);
            return 0;
        }
    }

    show_requester(app->win, "HDFMount - Unassign Error", "OK", "%s", err);
    set_status(app, "%s", err);
    return 0;
}

static void action_assign_current(GuiState *app) {
    char norm_drv[32];
    char assigned_drv[32];
    char err[160];
    ULONG override_dt = 0;
    int st;

    sync_string_gadgets(app);

    if (!app->cur_file[0]) {
        char picked[256];
        if (!ask_asl_image_file(app, "Choose HDF or VHD File to Assign", picked, sizeof(picked))) {
            return;
        }
        inspect_current_path(app, picked);
    } else if (!app->has_valid_info || strcasecmp(app->cur_file, app->cur_info.file_path) != 0) {
        inspect_current_path(app, app->cur_file);
    }

    if (!app->has_valid_info) {
        return;
    }

    /* Mount ALL partitions of an RDB image if selected_part == -1 */
    if (app->cur_info.format == HDF_FMT_RDB && app->selected_part < 0) {
        int p, mounted_ok = 0;
        char first_drv[32];
        first_drv[0] = '\0';

        for (p = 0; p < (int)app->cur_info.num_parts; p++) {
            char target_drv[32];
            /* Prefer RDB partition's own name if free, otherwise next free HDFx */
            if (mount_check_drive_status(app->cur_info.parts[p].drive_name, NULL) == 0) {
                snprintf(target_drv, sizeof(target_drv), "%s", app->cur_info.parts[p].drive_name);
            } else if (!mount_find_free_drive_name("HDF", target_drv, sizeof(target_drv))) {
                break;
            }
            if (mount_assign_hdf(&app->cur_info, p, target_drv, app->read_only_mode, 0,
                                 assigned_drv, sizeof(assigned_drv), err, sizeof(err))) {
                if (!first_drv[0]) snprintf(first_drv, sizeof(first_drv), "%s", assigned_drv);
                mounted_ok++;
            } else {
                show_requester(app->win, "HDFMount - Mount Error", "OK",
                               "Partition %d (%s): %s",
                               p + 1, app->cur_info.parts[p].drive_name, err);
                break;
            }
        }
        refresh_mounted_list(app, first_drv);
        action_pick_next_free_drive(app);
        if (mounted_ok > 0) {
            set_status(app, "Assigned %d RDB partition(s) from %s",
                       mounted_ok, basename_of(app->cur_info.file_path));
        }
        return;
    }

    if (!app->cur_drive[0]) {
        action_pick_next_free_drive(app);
    }

    if (!mount_normalize_drive_name(app->cur_drive, norm_drv, sizeof(norm_drv))) {
        show_requester(app->win, "HDFMount", "OK",
                       "Invalid AmigaDOS drive name '%s'.\nExample valid names: HDF0, HDF1, GAMES, DH2",
                       app->cur_drive);
        return;
    }

    /* Check if target drive name is already assigned by HDFMount -> offer 1-click Swap! */
    st = mount_check_drive_status(norm_drv, NULL);
    if (st == 1) {
        const char *old_file = "(active image)";
        int i;
        LONG choice;
        for (i = 0; i < app->mounted_count; i++) {
            if (strcasecmp(app->mounted[i].drive_name, norm_drv) == 0) {
                old_file = app->mounted[i].file_path;
                break;
            }
        }
        choice = show_requester(app->win, "HDFMount - Drive Already Assigned",
                                "Swap Image|Use Next Free|Cancel",
                                "Drive %s: is currently assigned to:\n%s\n\n"
                                "Do you want to unassign %s: and assign:\n%s ?",
                                norm_drv, old_file, norm_drv, basename_of(app->cur_info.file_path));
        if (choice == 1) {
            if (!perform_unassign_with_prompt(app, norm_drv)) {
                refresh_mounted_list(app, NULL);
                return;
            }
        } else if (choice == 2) {
            if (!mount_find_free_drive_name("HDF", norm_drv, sizeof(norm_drv))) {
                show_requester(app->win, "HDFMount", "OK", "No free HDFx: drive names available.");
                return;
            }
            snprintf(app->cur_drive, sizeof(app->cur_drive), "%s", norm_drv);
            if (app->win && app->gad_drive) {
                GT_SetGadgetAttrs(app->gad_drive, app->win, NULL,
                                  GTST_String, (ULONG)app->cur_drive,
                                  TAG_DONE);
            }
        } else {
            return;
        }
    } else if (st == 2) {
        show_requester(app->win, "HDFMount - Name In Use", "OK",
                       "'%s:' is already used by an existing AmigaOS drive, volume, or assign.\n"
                       "Click 'Next Free' or enter another drive name (e.g. HDF0).",
                       norm_drv);
        return;
    }

    if (app->cur_info.format == HDF_FMT_RAW && app->raw_fs_override != 0) {
        override_dt = app->raw_fs_override;
    }

    if (!mount_assign_hdf(&app->cur_info,
                          (app->selected_part >= 0) ? app->selected_part : 0,
                          norm_drv,
                          app->read_only_mode,
                          override_dt,
                          assigned_drv,
                          sizeof(assigned_drv),
                          err,
                          sizeof(err))) {
        show_requester(app->win, "HDFMount - Assign Failed", "OK", "%s", err);
        set_status(app, "Assign failed: %s", err);
        return;
    }

    refresh_mounted_list(app, assigned_drv);

    /* Advance Drive field to next free HDFx so mounting another image is effortless */
    {
        char next_drv[32];
        if (mount_find_free_drive_name("HDF", next_drv, sizeof(next_drv))) {
            snprintf(app->cur_drive, sizeof(app->cur_drive), "%s", next_drv);
            if (app->win && app->gad_drive) {
                GT_SetGadgetAttrs(app->gad_drive, app->win, NULL,
                                  GTST_String, (ULONG)app->cur_drive,
                                  TAG_DONE);
            }
        }
    }

    set_status(app, "Assigned %s as %s: (%s)",
               basename_of(app->cur_info.file_path),
               assigned_drv,
               hdf_container_label(app->cur_info.container_type));
}

static void action_unassign_selected(GuiState *app) {
    char target_drv[32];

    if (app->mounted_count <= 0 || app->selected_mounted < 0 || app->selected_mounted >= app->mounted_count) {
        set_status(app, "No assigned drive selected to unassign");
        return;
    }

    snprintf(target_drv, sizeof(target_drv), "%s", app->mounted[app->selected_mounted].drive_name);
    if (perform_unassign_with_prompt(app, target_drv)) {
        /* Put the newly freed drive name into the Drive box so user can assign a new HDF/VHD right onto it! */
        snprintf(app->cur_drive, sizeof(app->cur_drive), "%s", target_drv);
        if (app->win && app->gad_drive) {
            GT_SetGadgetAttrs(app->gad_drive, app->win, NULL,
                              GTST_String, (ULONG)app->cur_drive,
                              TAG_DONE);
        }
        refresh_mounted_list(app, NULL);
        set_status(app, "Unassigned %s: — choose a new HDF/VHD file to assign", target_drv);
    }
}

static void action_swap_selected(GuiState *app) {
    char target_drv[32];
    char picked[256];
    char assigned_drv[32];
    char err[160];
    int was_ro;

    if (app->mounted_count <= 0 || app->selected_mounted < 0 || app->selected_mounted >= app->mounted_count) {
        set_status(app, "No assigned drive selected to swap");
        return;
    }

    snprintf(target_drv, sizeof(target_drv), "%s", app->mounted[app->selected_mounted].drive_name);
    was_ro = app->read_only_mode;

    if (!ask_asl_image_file(app, "Choose New HDF or VHD File for Selected Drive", picked, sizeof(picked))) {
        return;
    }

    inspect_current_path(app, picked);
    if (!app->has_valid_info) {
        return;
    }

    if (!perform_unassign_with_prompt(app, target_drv)) {
        return;
    }

    if (!mount_assign_hdf(&app->cur_info,
                          0,
                          target_drv,
                          was_ro || app->cur_info.host_read_only,
                          (app->cur_info.format == HDF_FMT_RAW) ? app->raw_fs_override : 0,
                          assigned_drv,
                          sizeof(assigned_drv),
                          err,
                          sizeof(err))) {
        refresh_mounted_list(app, NULL);
        show_requester(app->win, "HDFMount - Swap Failed", "OK",
                       "Unassigned %s:, but mounting new image failed:\n%s", target_drv, err);
        set_status(app, "Swap mount failed: %s", err);
        return;
    }

    refresh_mounted_list(app, assigned_drv);
    set_status(app, "Swapped %s: to %s (%s)",
               assigned_drv,
               basename_of(app->cur_info.file_path),
               hdf_container_label(app->cur_info.container_type));
}

static void action_unassign_all(GuiState *app) {
    char err[160];
    int n;

    if (app->mounted_count == 0) {
        set_status(app, "No assigned drives to unassign");
        return;
    }

    n = mount_unassign_all(0, err, sizeof(err));
    if (n < 0) {
        if (strstr(err, "open files") != NULL) {
            LONG choice = show_requester(app->win, "HDFMount - Drive In Use",
                                         "Force Unassign All|Cancel",
                                         "%s\n\nForce unassign all drives anyway?", err);
            if (choice == 1) {
                n = mount_unassign_all(1, err, sizeof(err));
            } else {
                refresh_mounted_list(app, NULL);
                return;
            }
        }
        if (n < 0) {
            show_requester(app->win, "HDFMount - Unassign All Error", "OK", "%s", err);
        }
    }

    refresh_mounted_list(app, NULL);
    action_pick_next_free_drive(app);
    if (n >= 0) {
        set_status(app, "Unassigned all HDF/VHD drives");
    }
}

static void show_about(GuiState *app) {
    show_requester(app->win,
                   "About HDFMount",
                   "OK",
                   "HDFMount " HDFMOUNT_VERSION " (" HDFMOUNT_DATE ")\n"
                   "Native 68000 AmigaOS HDF & VHD Drive Mounter\n\n"
                   "- Supports Single-Partition & RDB .hdf and .vhd files\n"
                   "- Supports both Fixed VHD and Dynamic (Sparse) VHD\n"
                   "- Built-in resident hdfmount.device (no external DEVS: needed)\n"
                   "- Assigned drives stay active even after closing HDFMount");
}

static int build_gui_window(GuiState *app) {
    WORD win_w, win_h, top_y, margin_x = 8, inner_w;
    WORD list_h, row_h, gap_y;
    struct Gadget *gad;
    struct NewGadget ng;

    app->screen = LockPubScreen(NULL);
    if (!app->screen) return 0;

    app->vi = GetVisualInfoA(app->screen, NULL);
    if (!app->vi) return 0;

    win_w = 592;
    if (win_w > app->screen->Width - 4) {
        win_w = app->screen->Width - 4;
    }

    /* Adapt gracefully between 640x200 NTSC and 640x256+ PAL / RTG screens */
    top_y = app->screen->WBorTop + app->screen->Font->ta_YSize + 1;
    if (app->screen->Height < 235) {
        row_h  = 13;
        gap_y  = 2;
        list_h = 52;
    } else {
        row_h  = 14;
        gap_y  = 4;
        list_h = (app->screen->Height >= 280) ? 84 : 68;
    }

    inner_w = win_w - margin_x * 2 - app->screen->WBorLeft - app->screen->WBorRight;
    gad = CreateContext(&app->glist);
    if (!gad) return 0;

    {
        WORD left = app->screen->WBorLeft + margin_x;
        WORD y    = top_y + 14;
        WORD browse_w = 132;
        WORD lbl_w    = 48;

        /* 1. Assigned Drives ListView */
        memset(&ng, 0, sizeof(ng));
        ng.ng_LeftEdge   = left;
        ng.ng_TopEdge    = y;
        ng.ng_Width      = inner_w;
        ng.ng_Height     = list_h;
        ng.ng_GadgetText = (STRPTR)"Assigned HDF / VHD Drives:";
        ng.ng_TextAttr   = &g_topaz8;
        ng.ng_GadgetID   = GID_DRIVES_LIST;
        ng.ng_Flags      = PLACETEXT_ABOVE;
        ng.ng_VisualInfo = app->vi;

        app->gad_list = gad = CreateGadget(LISTVIEW_KIND, gad, &ng,
                                           GTLV_Labels,       (ULONG)&app->drive_rows_list,
                                           GTLV_ShowSelected, NULL,
                                           GTLV_Selected,     0,
                                           TAG_DONE);
        y += list_h + gap_y + 2;

        /* 2. Image Path String + Choose HDF/VHD... Button */
        memset(&ng, 0, sizeof(ng));
        ng.ng_LeftEdge   = left + lbl_w;
        ng.ng_TopEdge    = y;
        ng.ng_Width      = inner_w - lbl_w - browse_w - 4;
        ng.ng_Height     = row_h;
        ng.ng_GadgetText = (STRPTR)"Image:";
        ng.ng_TextAttr   = &g_topaz8;
        ng.ng_GadgetID   = GID_FILE_STR;
        ng.ng_Flags      = PLACETEXT_LEFT;
        ng.ng_VisualInfo = app->vi;

        app->gad_file = gad = CreateGadget(STRING_KIND, gad, &ng,
                                           GTST_String,   (ULONG)app->cur_file,
                                           GTST_MaxChars, 255,
                                           TAG_DONE);

        memset(&ng, 0, sizeof(ng));
        ng.ng_LeftEdge   = left + inner_w - browse_w;
        ng.ng_TopEdge    = y;
        ng.ng_Width      = browse_w;
        ng.ng_Height     = row_h;
        ng.ng_GadgetText = (STRPTR)"Choose HDF/VHD...";
        ng.ng_TextAttr   = &g_topaz8;
        ng.ng_GadgetID   = GID_BROWSE_BTN;
        ng.ng_Flags      = PLACETEXT_IN;
        ng.ng_VisualInfo = app->vi;

        gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
        y += row_h + gap_y;

        /* 3. Live Image Inspection Summary */
        memset(&ng, 0, sizeof(ng));
        ng.ng_LeftEdge   = left + lbl_w;
        ng.ng_TopEdge    = y;
        ng.ng_Width      = inner_w - lbl_w;
        ng.ng_Height     = row_h;
        ng.ng_GadgetText = (STRPTR)"Info:";
        ng.ng_TextAttr   = &g_topaz8;
        ng.ng_GadgetID   = GID_INFO_TEXT;
        ng.ng_Flags      = PLACETEXT_LEFT;
        ng.ng_VisualInfo = app->vi;

        app->gad_info = gad = CreateGadget(TEXT_KIND, gad, &ng,
                                           GTTX_Text,   (ULONG)app->info_disp,
                                           GTTX_Border, TRUE,
                                           TAG_DONE);
        y += row_h + gap_y + 1;

        /* 4. Drive Name + Next Free + RDB Partition Cycler + Read/Write Mode */
        {
            WORD drv_str_w = 72;
            WORD next_w    = 84;
            WORD part_w    = 104;
            WORD mode_lbl  = 46;
            WORD cur_x     = left + lbl_w;

            memset(&ng, 0, sizeof(ng));
            ng.ng_LeftEdge   = cur_x;
            ng.ng_TopEdge    = y;
            ng.ng_Width      = drv_str_w;
            ng.ng_Height     = row_h;
            ng.ng_GadgetText = (STRPTR)"Drive:";
            ng.ng_TextAttr   = &g_topaz8;
            ng.ng_GadgetID   = GID_DRIVE_STR;
            ng.ng_Flags      = PLACETEXT_LEFT;
            ng.ng_VisualInfo = app->vi;

            app->gad_drive = gad = CreateGadget(STRING_KIND, gad, &ng,
                                                GTST_String,   (ULONG)app->cur_drive,
                                                GTST_MaxChars, 30,
                                                TAG_DONE);
            cur_x += drv_str_w + 4;

            memset(&ng, 0, sizeof(ng));
            ng.ng_LeftEdge   = cur_x;
            ng.ng_TopEdge    = y;
            ng.ng_Width      = next_w;
            ng.ng_Height     = row_h;
            ng.ng_GadgetText = (STRPTR)"Next Free";
            ng.ng_TextAttr   = &g_topaz8;
            ng.ng_GadgetID   = GID_NEXT_BTN;
            ng.ng_Flags      = PLACETEXT_IN;
            ng.ng_VisualInfo = app->vi;

            gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
            cur_x += next_w + 4;

            memset(&ng, 0, sizeof(ng));
            ng.ng_LeftEdge   = cur_x;
            ng.ng_TopEdge    = y;
            ng.ng_Width      = part_w;
            ng.ng_Height     = row_h;
            ng.ng_GadgetText = (STRPTR)"Cycle Part";
            ng.ng_TextAttr   = &g_topaz8;
            ng.ng_GadgetID   = GID_PART_BTN;
            ng.ng_Flags      = PLACETEXT_IN;
            ng.ng_VisualInfo = app->vi;

            app->gad_part = gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
            cur_x += part_w + mode_lbl + 4;

            memset(&ng, 0, sizeof(ng));
            ng.ng_LeftEdge   = cur_x;
            ng.ng_TopEdge    = y;
            ng.ng_Width      = (left + inner_w) - cur_x;
            ng.ng_Height     = row_h;
            ng.ng_GadgetText = (STRPTR)"Mode:";
            ng.ng_TextAttr   = &g_topaz8;
            ng.ng_GadgetID   = GID_MODE_CYC;
            ng.ng_Flags      = PLACETEXT_LEFT;
            ng.ng_VisualInfo = app->vi;

            app->gad_mode = gad = CreateGadget(CYCLE_KIND, gad, &ng,
                                               GTCY_Labels, (ULONG)g_mode_labels,
                                               GTCY_Active, app->read_only_mode ? 1 : 0,
                                               TAG_DONE);
        }
        y += row_h + gap_y + 2;

        /* 5. Action Buttons Row */
        {
            WORD gap_x = 4;
            WORD w_mount  = 126;
            WORD w_swap   = 118;
            WORD w_unmnt  = 92;
            WORD w_unall  = 98;
            WORD w_refr   = 66;
            WORD w_quit   = inner_w - (w_mount + w_swap + w_unmnt + w_unall + w_refr + gap_x * 5);
            WORD bx       = left;

            if (w_quit < 48) {
                w_mount -= 8;
                w_swap  -= 8;
                w_quit   = inner_w - (w_mount + w_swap + w_unmnt + w_unall + w_refr + gap_x * 5);
            }

            memset(&ng, 0, sizeof(ng));
            ng.ng_TopEdge    = y;
            ng.ng_Height     = row_h + 1;
            ng.ng_TextAttr   = &g_topaz8;
            ng.ng_Flags      = PLACETEXT_IN;
            ng.ng_VisualInfo = app->vi;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_mount;
            ng.ng_GadgetText = (STRPTR)"Assign / Mount";
            ng.ng_GadgetID   = GID_MOUNT_BTN;
            gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
            bx += w_mount + gap_x;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_swap;
            ng.ng_GadgetText = (STRPTR)"Swap / New...";
            ng.ng_GadgetID   = GID_SWAP_BTN;
            app->gad_swap = gad = CreateGadget(BUTTON_KIND, gad, &ng,
                                               GA_Disabled, (app->mounted_count == 0) ? TRUE : FALSE,
                                               TAG_DONE);
            bx += w_swap + gap_x;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_unmnt;
            ng.ng_GadgetText = (STRPTR)"Unassign";
            ng.ng_GadgetID   = GID_UNMOUNT_BTN;
            app->gad_unmount = gad = CreateGadget(BUTTON_KIND, gad, &ng,
                                                  GA_Disabled, (app->mounted_count == 0) ? TRUE : FALSE,
                                                  TAG_DONE);
            bx += w_unmnt + gap_x;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_unall;
            ng.ng_GadgetText = (STRPTR)"Unassign All";
            ng.ng_GadgetID   = GID_UNMOUNT_ALL_BTN;
            gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
            bx += w_unall + gap_x;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_refr;
            ng.ng_GadgetText = (STRPTR)"Refresh";
            ng.ng_GadgetID   = GID_REFRESH_BTN;
            gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
            bx += w_refr + gap_x;

            ng.ng_LeftEdge   = bx;
            ng.ng_Width      = w_quit;
            ng.ng_GadgetText = (STRPTR)"Quit";
            ng.ng_GadgetID   = GID_QUIT_BTN;
            gad = CreateGadget(BUTTON_KIND, gad, &ng, TAG_DONE);
        }
        y += row_h + 1 + gap_y;

        /* 6. Status Bar */
        memset(&ng, 0, sizeof(ng));
        ng.ng_LeftEdge   = left;
        ng.ng_TopEdge    = y;
        ng.ng_Width      = inner_w;
        ng.ng_Height     = row_h;
        ng.ng_GadgetText = NULL;
        ng.ng_TextAttr   = &g_topaz8;
        ng.ng_GadgetID   = GID_STATUS_TEXT;
        ng.ng_VisualInfo = app->vi;

        app->gad_status = gad = CreateGadget(TEXT_KIND, gad, &ng,
                                             GTTX_Text,   (ULONG)app->status_disp,
                                             GTTX_Border, TRUE,
                                             TAG_DONE);
        y += row_h + 4;
        win_h = y + app->screen->WBorBottom;
    }

    if (!gad) return 0;

    app->win = OpenWindowTags(
        NULL,
        WA_Left,         (app->screen->Width > win_w) ? ((app->screen->Width - win_w) / 2) : 0,
        WA_Top,          (app->screen->Height > win_h) ? ((app->screen->Height - win_h) / 2) : 0,
        WA_Width,        win_w,
        WA_Height,       win_h,
        WA_Title,        (ULONG)"HDFMount " HDFMOUNT_VERSION " - HDF & VHD Drive Mounter",
        WA_PubScreen,    (ULONG)app->screen,
        WA_Gadgets,      (ULONG)app->glist,
        WA_DragBar,      TRUE,
        WA_DepthGadget,  TRUE,
        WA_CloseGadget,  TRUE,
        WA_Activate,     TRUE,
        WA_SmartRefresh, TRUE,
        WA_NewLookMenus, TRUE,
        WA_IDCMP,        IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | IDCMP_MENUPICK |
                         IDCMP_GADGETUP | IDCMP_GADGETDOWN | IDCMP_MOUSEMOVE |
                         LISTVIEWIDCMP | STRINGIDCMP | BUTTONIDCMP | CYCLEIDCMP,
        TAG_DONE);

    if (!app->win) return 0;

    GT_RefreshWindow(app->win, NULL);

    app->menu = CreateMenusA(g_menus, NULL);
    if (app->menu) {
        if (LayoutMenus(app->menu, app->vi, GTMN_NewLookMenus, TRUE, TAG_DONE)) {
            SetMenuStrip(app->win, app->menu);
        }
    }

    return 1;
}

static void cleanup_gui(GuiState *app) {
    if (app->win) {
        if (app->menu) {
            ClearMenuStrip(app->win);
        }
        CloseWindow(app->win);
        app->win = NULL;
    }
    if (app->menu) {
        FreeMenus(app->menu);
        app->menu = NULL;
    }
    if (app->glist) {
        FreeGadgets(app->glist);
        app->glist = NULL;
    }
    if (app->vi) {
        FreeVisualInfo(app->vi);
        app->vi = NULL;
    }
    if (app->screen) {
        UnlockPubScreen(NULL, app->screen);
        app->screen = NULL;
    }
    if (AslBase) {
        CloseLibrary(AslBase);
        AslBase = NULL;
    }
    if (GadToolsBase) {
        CloseLibrary(GadToolsBase);
        GadToolsBase = NULL;
    }
    if (GfxBase) {
        CloseLibrary((struct Library *)GfxBase);
        GfxBase = NULL;
    }
    if (IntuitionBase) {
        CloseLibrary((struct Library *)IntuitionBase);
        IntuitionBase = NULL;
    }
}

static int handle_menu_pick(GuiState *app, UWORD menu_num) {
    while (menu_num != MENUNULL) {
        struct MenuItem *mi = ItemAddress(app->menu, menu_num);
        if (!mi) break;

        switch ((ULONG)GTMENUITEM_USERDATA(mi)) {
            case MID_CHOOSE:
            {
                char picked[256];
                if (ask_asl_image_file(app, "Choose HDF or VHD Image File", picked, sizeof(picked))) {
                    inspect_current_path(app, picked);
                }
                break;
            }
            case MID_INSPECT:
                sync_string_gadgets(app);
                inspect_current_path(app, app->cur_file);
                break;
            case MID_REFRESH:
                refresh_mounted_list(app, NULL);
                set_status(app, "Refreshed — %d HDF/VHD drive(s) active", app->mounted_count);
                break;
            case MID_ABOUT:
                show_about(app);
                break;
            case MID_QUIT:
                return 1;
            case MID_ASSIGN:
                action_assign_current(app);
                break;
            case MID_SWAP:
                action_swap_selected(app);
                break;
            case MID_UNASSIGN:
                action_unassign_selected(app);
                break;
            case MID_UNASSIGN_ALL:
                action_unassign_all(app);
                break;
            case MID_NEXT_FREE:
                action_pick_next_free_drive(app);
                break;
            case MID_FS_AUTO:
                app->raw_fs_override = 0;
                set_status(app, "Raw image filesystem: Auto (FFS DOS\\1)");
                break;
            case MID_FS_FFS:
                app->raw_fs_override = 0x444F5301UL;
                set_status(app, "Raw image filesystem override: FFS (DOS\\1)");
                break;
            case MID_FS_FFS_INTL:
                app->raw_fs_override = 0x444F5303UL;
                set_status(app, "Raw image filesystem override: FFS Intl (DOS\\3)");
                break;
            case MID_FS_OFS:
                app->raw_fs_override = 0x444F5300UL;
                set_status(app, "Raw image filesystem override: OFS (DOS\\0)");
                break;
            default:
                break;
        }
        menu_num = mi->NextSelect;
    }
    return 0;
}

int gui_run(const char *initial_file, const char *initial_drive, int initial_readonly) {
    GuiState *app;
    int quit = 0;

    IntuitionBase = (struct IntuitionBase *)OpenLibrary((STRPTR)"intuition.library", 36);
    GfxBase       = (struct GfxBase *)OpenLibrary((STRPTR)"graphics.library", 36);
    GadToolsBase  = OpenLibrary((STRPTR)"gadtools.library", 36);
    if (!IntuitionBase || !GfxBase || !GadToolsBase) {
        if (GadToolsBase)  CloseLibrary(GadToolsBase);
        if (GfxBase)       CloseLibrary((struct Library *)GfxBase);
        if (IntuitionBase) CloseLibrary((struct Library *)IntuitionBase);
        printf("HDFMount GUI requires Kickstart 2.04+ (V36).\n");
        return RETURN_FAIL;
    }

    app = (GuiState *)calloc(1, sizeof(GuiState));
    if (!app) {
        cleanup_gui(app);
        return RETURN_FAIL;
    }

    gui_init_list(&app->drive_rows_list);
    app->selected_mounted = -1;
    app->read_only_mode   = initial_readonly ? 1 : 0;

    if (initial_drive && *initial_drive) {
        if (!mount_normalize_drive_name(initial_drive, app->cur_drive, sizeof(app->cur_drive))) {
            mount_find_free_drive_name("HDF", app->cur_drive, sizeof(app->cur_drive));
        }
    } else {
        mount_find_free_drive_name("HDF", app->cur_drive, sizeof(app->cur_drive));
    }

    snprintf(app->info_disp,   sizeof(app->info_disp),   "Choose an .hdf or .vhd image file to inspect & assign");
    snprintf(app->status_disp, sizeof(app->status_disp), "Ready — choose an HDF or VHD file and click Assign / Mount");

    refresh_mounted_list(app, NULL);

    if (!build_gui_window(app)) {
        cleanup_gui(app);
        free(app);
        printf("HDFMount: failed to open Workbench window.\n");
        return RETURN_FAIL;
    }

    refresh_mounted_list(app, NULL);
    if (app->mounted_count > 0) {
        set_status(app, "%d HDF/VHD drive(s) currently assigned — select one to Unassign or Swap",
                   app->mounted_count);
    }

    if (initial_file && *initial_file) {
        inspect_current_path(app, initial_file);
    }

    while (!quit) {
        struct IntuiMessage *imsg;
        WaitPort(app->win->UserPort);

        while ((imsg = GT_GetIMsg(app->win->UserPort)) != NULL) {
            ULONG cl          = imsg->Class;
            UWORD code        = imsg->Code;
            struct Gadget *gd = (struct Gadget *)imsg->IAddress;

            GT_ReplyIMsg(imsg);

            switch (cl) {
                case IDCMP_REFRESHWINDOW:
                    GT_BeginRefresh(app->win);
                    GT_EndRefresh(app->win, TRUE);
                    break;

                case IDCMP_CLOSEWINDOW:
                    quit = 1;
                    break;

                case IDCMP_MENUPICK:
                    if (handle_menu_pick(app, code)) {
                        quit = 1;
                    }
                    break;

                case IDCMP_GADGETUP:
                    if (!gd) break;
                    switch (gd->GadgetID) {
                        case GID_DRIVES_LIST:
                            if (app->mounted_count > 0 && (int)code < app->mounted_count) {
                                const MountedDriveInfo *m = &app->mounted[code];
                                app->selected_mounted = (int)code;
                                set_status(app, "%s: [%s] -> %s (%s)",
                                           m->drive_name,
                                           m->volume_name,
                                           m->file_path,
                                           hdf_container_label(m->container_type));
                            }
                            break;

                        case GID_FILE_STR:
                            sync_string_gadgets(app);
                            inspect_current_path(app, app->cur_file);
                            break;

                        case GID_BROWSE_BTN:
                        {
                            char picked[256];
                            if (ask_asl_image_file(app, "Choose HDF or VHD Image File", picked, sizeof(picked))) {
                                inspect_current_path(app, picked);
                            }
                            break;
                        }

                        case GID_DRIVE_STR:
                            sync_string_gadgets(app);
                            break;

                        case GID_NEXT_BTN:
                            action_pick_next_free_drive(app);
                            break;

                        case GID_PART_BTN:
                            action_cycle_partition(app);
                            break;

                        case GID_MODE_CYC:
                            app->read_only_mode = (code != 0) ? 1 : 0;
                            break;

                        case GID_MOUNT_BTN:
                            action_assign_current(app);
                            break;

                        case GID_SWAP_BTN:
                            action_swap_selected(app);
                            break;

                        case GID_UNMOUNT_BTN:
                            action_unassign_selected(app);
                            break;

                        case GID_UNMOUNT_ALL_BTN:
                            action_unassign_all(app);
                            break;

                        case GID_REFRESH_BTN:
                            refresh_mounted_list(app, NULL);
                            set_status(app, "Refreshed — %d HDF/VHD drive(s) active", app->mounted_count);
                            break;

                        case GID_QUIT_BTN:
                            quit = 1;
                            break;

                        default:
                            break;
                    }
                    break;

                default:
                    break;
            }
        }
    }

    cleanup_gui(app);
    free(app);
    return RETURN_OK;
}
