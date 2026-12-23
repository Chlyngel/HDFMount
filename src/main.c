/*
 * main.c - Workbench & AmigaShell entry point for HDFMount
 */

#include "hdfdev.h"
#include "gui.h"
#include "cli.h"

#include <stdio.h>
#include <string.h>

#include <exec/types.h>
#include <dos/dos.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/icon.h>

/* AmigaOS Version Tag (readable via AmigaShell 'Version HDFMount') */
const char __attribute__((used)) version_tag[] =
    "$VER: HDFMount " HDFMOUNT_VERSION " (" HDFMOUNT_DATE ") HDF & VHD Drive Mounter";

/* Generous 32 KB stack size under libnix / AmigaOS */
unsigned long __stack = 32768;

struct Library *IconBase = NULL;

static void resolve_wb_startup(struct WBStartup *wb,
                               char *out_file, size_t file_sz,
                               char *out_drive, size_t drive_sz,
                               int *out_ro) {
    out_file[0]  = '\0';
    out_drive[0] = '\0';
    *out_ro      = 0;

    if (!wb || wb->sm_NumArgs < 1) return;

    /* 1. Check Shift-clicked project icon argument (.hdf / .vhd) */
    if (wb->sm_NumArgs >= 2 && wb->sm_ArgList[1].wa_Name && wb->sm_ArgList[1].wa_Name[0]) {
        if (wb->sm_ArgList[1].wa_Lock) {
            if (NameFromLock(wb->sm_ArgList[1].wa_Lock, (STRPTR)out_file, (LONG)file_sz)) {
                AddPart((STRPTR)out_file, (STRPTR)wb->sm_ArgList[1].wa_Name, (LONG)file_sz);
            }
        }
        if (!out_file[0]) {
            snprintf(out_file, file_sz, "%s", (const char *)wb->sm_ArgList[1].wa_Name);
        }
    }

    /* 2. Read optional FILE=, DRIVE=, READONLY= ToolTypes from HDFMount.info */
    IconBase = OpenLibrary((STRPTR)"icon.library", 36);
    if (IconBase) {
        BPTR old_dir = CurrentDir(wb->sm_ArgList[0].wa_Lock);
        struct DiskObject *dobj = GetDiskObject((STRPTR)wb->sm_ArgList[0].wa_Name);
        if (dobj) {
            STRPTR val;
            if (!out_file[0]) {
                val = FindToolType((CONST_STRPTR *)dobj->do_ToolTypes, (STRPTR)"FILE");
                if (val && *val) {
                    snprintf(out_file, file_sz, "%s", (const char *)val);
                }
            }
            val = FindToolType((CONST_STRPTR *)dobj->do_ToolTypes, (STRPTR)"DRIVE");
            if (val && *val) {
                snprintf(out_drive, drive_sz, "%s", (const char *)val);
            }
            val = FindToolType((CONST_STRPTR *)dobj->do_ToolTypes, (STRPTR)"READONLY");
            if (val && (!*val || MatchToolValue(val, (STRPTR)"YES") ||
                        MatchToolValue(val, (STRPTR)"TRUE") || MatchToolValue(val, (STRPTR)"1"))) {
                *out_ro = 1;
            }
            FreeDiskObject(dobj);
        }
        CurrentDir(old_dir);
        CloseLibrary(IconBase);
        IconBase = NULL;
    }
}

int main(int argc, char **argv) {
    (void)version_tag;

    /* Workbench launch: libnix passes argc == 0 and argv == (char **)WBStartup */
    if (argc == 0) {
        struct WBStartup *wb = (struct WBStartup *)argv;
        char init_file[256];
        char init_drive[32];
        int  init_ro = 0;

        resolve_wb_startup(wb, init_file, sizeof(init_file),
                           init_drive, sizeof(init_drive), &init_ro);
        return gui_run(init_file[0] ? init_file : NULL,
                       init_drive[0] ? init_drive : NULL,
                       init_ro);
    }

    /* AmigaShell / CLI launch */
    return cli_run(argc, argv);
}
