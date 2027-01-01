/*
 * pfs_repair.h - consistency check and in-place repair for PFS3.
 */
#ifndef PFS_REPAIR_H
#define PFS_REPAIR_H

#include "ffs_repair.h"     /* RepairOpts */

LONG PfsCheck_Run (struct BlockDev *bd, const struct VolumeInfo *vi, struct Report *rep);
LONG PfsRepair_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RepairOpts *opts, struct Report *rep);

#endif /* PFS_REPAIR_H */
