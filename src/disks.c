/*
 * disks.c - every partition on every disk, mounted or not (Amiga only).
 *
 * Volume_EnumerateMounted() shows what the running system made of the
 * disks.  A partition is missing there when the system never mounted it:
 * its filesystem handler is not available, the partition is marked "do
 * not mount", the driver was loaded after boot, or the machine was booted
 * from a floppy.  Those are exactly the ones a repair tool is needed for,
 * so this walks the disk drivers instead and reads each disk's RDB.
 *
 * Which drivers, and how many units: the tables and the two-phase name
 * scan are AmiPart's (src/devices.c), which has met a lot of real
 * controllers.  Units are only ever opened through their device driver.
 */
#ifndef DISKREPAIR_HOST

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <dos/filehandler.h>
#include <proto/exec.h>
#include <proto/dos.h>

#include "clib.h"
#include "blockdev.h"
#include "volume.h"

extern struct ExecBase *SysBase;

#define MAX_DRIVERS 24

/*
 * Exact-match blacklist - devices that are never disk controllers.
 * Derived from HDToolBox 3.9 ASKDEVICE blacklist (~120 entries) plus
 * our own additions.  Case-insensitive comparison used below.
 */
static const char * const skip_devs[] = {
    /* Floppy */
    "trackdisk.device", "floppy.device", "axlfloppy.device",
    "fd.device", "mfm.device",
    /* Serial / Modem */
    "8n1.device", "a2232_serial.device", "a2232.device",
    "baudbandit.device", "cbmser.device", "diskserial.device",
    "duart.device", "fossil.device", "ibmser.device",
    "ioblixser.device", "iosterixser.device", "modem0.device",
    "normal_serial.device", "oldser.device", "serio.device",
    "siosbx.device", "snoopser.device", "squirrelserial.device",
    "telser.device", "tnser.device", "v34serial.device",
    "varioser.device", "axlserial.device",
    /* Parallel / Printer */
    "a4066.device", "envoyprint.device", "gvppar.device",
    "hyperpar.device", "ibmprint.device", "ioblixpar.device",
    "iosterixpar.device", "lpr.device", "parallel.device",
    "variopar.device", "axlparallel.device", "cbmprinter.device",
    "icard.device", "netpar.device", "pc2amparallel.device",
    "powerpar.device", "powercom.device", "spool.device",
    /* Network / Ethernet */
    "a2060.device", "a2065.device", "amithlon_net.device",
    "ariadne.device", "ariadne_ii.device", "ariadnepar.device",
    "axl.device", "axlb.device", "ciwan.device", "gg.device",
    "gg_ne1000.device", "gg_ne2000.device", "hydra.device",
    "iwan.device", "magplip.device", "netinfo.device",
    "parnet.device", "plip.device", "pnet.device", "ppp.device",
    "pronet.device", "quicknet.device", "quicknet2.device",
    "sernet.device", "silversurfer.device", "slip.device",
    "x-surf.device", "powerne2k.device","3c589.device",
    /* accelerator-board network driver; exact name only - the same
       board's warpATA.device / warpSD.device ARE disk drivers */
    "warpnet.device",
    /* Audio */
    "audio.device", "ahi.device", "concierto.device",
    "player.device", "sdigi.device", "ssa_audio.device",
    /* Input / HID */
    "gameport.device", "input.device", "keyboard.device",
    /* Software / virtual storage (not real disks) */
    "ramdisk.device", "ramdrive.device", "hardfile.device",
    "vdisk.device", "diskspare.device", "hackdisk.device",
    "jdisk.device", "load.device", "map.device",
    "multidisk.device", "xpkdisk.device", "fmsdisk.device",
    /* CD-ROM / removable (HDToolBox excludes these too) */
    "asimcdfs.device", "cdtv.device", "mscd.device", "mshf.device",
    /* Clipboard / OS internals */
    "clipboard.device", "console.device", "narrator.device",
    "timer.device", "chipdev.device", "ch_dev.device",
    /* ISDN / telephony */
    "capi20.device", "isdnsurfer.device", "tn3270.device",
    /* Misc */
    "a2410.device", "amoksana.device", "appp.device",
    "asdg_cbmser.device", "bookmark.device", "cardmark.device",
    "crypt.device", "dialer.device", "example.device",
    "gvpser.device", "ipc.device", "multi-os.device",
    "pit.device", "sanamni.device", "scanner.device",
    "softlock.device",
    NULL
};

/*
 * Prefix blacklist - device names matching these prefixes are skipped.
 * Handles the HDToolBox wildcard patterns (e.g. "hyperCOM#?.device").
 */
static const char * const skip_prefixes[] = {
    "hypercom",   /* hyperCOM#?.device  */
    "tpspool",    /* tpspool#?.device   */
    "vmcisdn",    /* vmcisdn#?.device   */
    "scala",      /* scala#?.device     */
    NULL
};

/* Case-insensitive strcmp (names are pure ASCII). */
static int stricmp_local(const char *a, const char *b)
{
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if (ca == '\0') return 0;
    }
}

/* Case-insensitive strncmp for prefix check. */
static int strnicmp_local(const char *a, const char *b, ULONG n)
{
    ULONG i;
    for (i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if (ca == '\0') return 0;
    }
    return 0;
}

static BOOL is_skipped(const char *name)
{
    UWORD i;
    for (i = 0; skip_devs[i] != NULL; i++)
        if (stricmp_local(skip_devs[i], name) == 0) return TRUE;
    for (i = 0; skip_prefixes[i] != NULL; i++) {
        ULONG plen = strlen(skip_prefixes[i]);
        if (strnicmp_local(name, skip_prefixes[i], plen) == 0) return TRUE;
    }
    return FALSE;
}

/*
 * Returns TRUE if name contains the substring "scs" or "ide"
 * (case-insensitive).  Used to bypass the blacklist for SCSI/IDE
 * controllers that AmigaOS may have renamed (e.g. appended a digit).
 */
static BOOL contains_scs_or_ide(const char *name)
{
    const char *p;
    for (p = name; p[0] && p[1] && p[2]; p++) {
        char a = p[0], b = p[1], c = p[2];
        if (a >= 'A' && a <= 'Z') a += 32;
        if (b >= 'A' && b <= 'Z') b += 32;
        if (c >= 'A' && c <= 'Z') c += 32;
        if (a == 's' && b == 'c' && c == 's') return TRUE;
        if (a == 'i' && b == 'd' && c == 'e') return TRUE;
    }
    return FALSE;
}

/* Highest unit worth opening, per driver; 7 for the ones not listed. */
static const struct { const char *name; ULONG max_unit; } known_devs[] = {
    { "scsi.device",       6 },
    { "ide.device",        3 },
    { "ata.device",        7 },
    { "uaehf.device",      9 },
    { "hddisk.device",     3 },
    { "gvpscsi.device",    6 },
    { "a4091.device",      6 },
    { "a4092.device",      6 },
    { "a4770.device",      6 },
    { "oktagon.device",    6 },
    { "fastlane.device",   6 },
    { "cybscsi.device",    6 },
    { "squirrel.device",   6 },
    { "buddha.device",     3 },
    { "fastata.device",    3 },
    { "highway.device",    3 },
    { NULL, 0 }
};

struct Drivers {
    UWORD count;
    char  names[MAX_DRIVERS][64];
};

static void add_name(struct Drivers *dl, const char *name)
{
    UWORD i;
    if (dl->count >= MAX_DRIVERS) return;
    for (i = 0; i < dl->count; i++)
        if (stricmp_local(dl->names[i], name) == 0) return;
    strncpy(dl->names[dl->count], name, 63);
    dl->names[dl->count][63] = '\0';
    dl->count++;
}

/* No I/O: the drivers behind the DOS device list, then every driver exec
 * has loaded - the second catches a controller none of whose disks mounted. */
static void scan_drivers(struct Drivers *dl)
{
    struct DosList *dol;
    struct Node    *node;

    memset(dl, 0, sizeof(*dl));

    dol = LockDosList(LDF_DEVICES | LDF_READ);
    while ((dol = NextDosEntry(dol, LDF_DEVICES)) != NULL) {
        struct FileSysStartupMsg *fssm;
        const UBYTE *bstr;
        UBYTE len, j;
        char  devname[64];
        BOOL  ok = TRUE;
        BPTR  startup = dol->dol_misc.dol_handler.dol_Startup;

        /* AUX:, SER:, PIPE: keep a small integer here, not a BPTR. */
        if ((ULONG)startup < 1024) continue;
        fssm = (struct FileSysStartupMsg *)BADDR(startup);
        if ((ULONG)fssm->fssm_Device < 1024) continue;

        bstr = (const UBYTE *)BADDR(fssm->fssm_Device);
        len  = bstr[0];
        if (len > 0 && bstr[len] == '\0') len--;      /* boot-time mounts count the NUL */
        if (len < 8 || len >= (UBYTE)sizeof(devname)) continue;
        memcpy(devname, bstr + 1, len);
        devname[len] = '\0';
        for (j = 0; j < len; j++)
            if (devname[j] < 0x20 || devname[j] > 0x7E) { ok = FALSE; break; }
        if (!ok || strcmp(devname + len - 7, ".device") != 0) continue;
        if (is_skipped(devname)) continue;
        add_name(dl, devname);
    }
    UnLockDosList(LDF_DEVICES | LDF_READ);

    Forbid();
    for (node = SysBase->DeviceList.lh_Head; node->ln_Succ != NULL; node = node->ln_Succ) {
        const char *name = node->ln_Name;
        ULONG namelen;
        if (!name) continue;
        namelen = strlen(name);
        if (namelen < 8 || namelen >= 64) continue;
        if (strcmp(name + namelen - 7, ".device") != 0) continue;
        if (is_skipped(name) && !contains_scs_or_ide(name)) continue;
        add_name(dl, name);
    }
    Permit();
}

void Volume_EnumerateAllDisks(struct VolumeList *vl, VolumeScanCB cb, void *ud)
{
    struct Drivers    *dl;
    struct VolumeList *disk;
    struct Process    *proc = (struct Process *)FindTask(NULL);
    APTR  saved_winptr = proc->pr_WindowPtr;
    UWORD d;
    BOOL  stop = FALSE;

    Volume_EnumerateMounted(vl);

    dl   = (struct Drivers *)AllocVec(sizeof(*dl), MEMF_PUBLIC | MEMF_CLEAR);
    disk = (struct VolumeList *)AllocVec(sizeof(*disk), MEMF_PUBLIC | MEMF_CLEAR);
    if (!dl || !disk) { if (dl) FreeVec(dl); if (disk) FreeVec(disk); return; }

    scan_drivers(dl);
    proc->pr_WindowPtr = (APTR)-1L;      /* no "please insert volume" while probing */

    for (d = 0; d < dl->count && !stop; d++) {
        ULONG max_unit = 7, unit;
        UWORD k;
        for (k = 0; known_devs[k].name != NULL; k++)
            if (stricmp_local(known_devs[k].name, dl->names[d]) == 0) { max_unit = known_devs[k].max_unit; break; }

        for (unit = 0; unit <= max_unit; unit++) {
            struct BlockDev *bd;
            UWORD i;
            if (cb && !cb(ud, dl->names[d], unit)) { stop = TRUE; break; }
            bd = BlockDev_Open(dl->names[d], unit);
            if (!bd) continue;
            if (Volume_ReadRDB(bd, disk)) {
                for (i = 0; i < disk->count && vl->count < MAX_VOLUMES; i++) {
                    /* Sharing blocks with an entry already listed: the system
                     * mounted it (or we met this disk under another name). */
                    if (Volume_FindOverlap(vl, &disk->v[i])) continue;
                    vl->v[vl->count++] = disk->v[i];
                }
            }
            BlockDev_Close(bd);
        }
    }

    proc->pr_WindowPtr = saved_winptr;
    FreeVec(disk);
    FreeVec(dl);
}

#endif /* !DISKREPAIR_HOST */
