/*
 * ffs_repair.h - in-place repair and rescue-to-path for OFS/FFS.
 */
#ifndef FFS_REPAIR_H
#define FFS_REPAIR_H

#include <exec/types.h>
#include "blockdev.h"
#include "volume.h"
#include "report.h"

struct RepairOpts {
    BOOL        dry;         /* plan only: nothing is written, no undo file */
    const char *undo_path;   /* required unless dry or no_undo; on another volume */
    BOOL        no_undo;     /* the user agreed to a repair that cannot be taken back */
    BOOL        boot_ok;     /* the user agreed to a repair of the boot volume,
                              * which ends with a restart (see undo.h) */
};

/* DOS return code: 0 repaired / nothing to do, 5 dry run with changes
 * planned, 20 not repaired (volume untouched, or - only after a failed
 * write - to be put back with UNDO). */
LONG FfsRepair_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RepairOpts *opts, struct Report *rep);

struct RescueOpts {
    BOOL deleted;            /* also copy deleted files that are still on the disk */
    BOOL only_deleted;       /* undelete: copy nothing but the deleted files */
};

struct RescueStats {
    ULONG dirs, files, bytes_kb;
    ULONG partial;           /* files copied with holes or cut short */
    ULONG failed;            /* could not be created at the destination */
    ULONG lost, deleted;     /* copied from outside the directory tree */
};

/* Copy everything readable to the destination opened with Out_Begin().
 * The volume is only read.  DOS return code. */
LONG FfsRescue_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RescueOpts *opts, struct Report *rep,
                   struct RescueStats *st);

LONG SfsRescue_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RescueOpts *opts, struct Report *rep,
                   struct RescueStats *st);
LONG PfsRescue_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RescueOpts *opts, struct Report *rep,
                   struct RescueStats *st);

#endif /* FFS_REPAIR_H */
