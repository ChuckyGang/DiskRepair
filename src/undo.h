/*
 * undo.h - the undo file of an in-place repair.
 *
 * Before the first block of a repair is written, the original contents
 * of every block about to change are saved here, and the file is closed.
 * UNDO puts them back.  The file must live on another volume.
 *
 * Layout (big-endian longs):
 *   "DRUN", version 1, partition start (device blocks), FS blocks in the
 *   partition, FS block size, record count, DOS type, 0
 *   then per record: block number (FS blocks from the partition start),
 *   block contents.
 */
#ifndef UNDO_H
#define UNDO_H

#include <exec/types.h>
#include "blockdev.h"
#include "volume.h"
#include "report.h"

/* i-th block to save: its number and its ORIGINAL contents. */
typedef BOOL (*UndoGet)(void *ud, ULONG i, ULONG *blk, const UBYTE **orig);

BOOL Undo_Write(const char *path, const struct VolumeInfo *vi, ULONG nblocks, ULONG bsz,
                ULONG count, UndoGet get, void *ud, char *err, ULONG errlen);

/* Write the saved blocks back.  Returns a DOS return code. */
LONG Undo_Restore(struct BlockDev *bd, const struct VolumeInfo *vi, const char *path,
                  BOOL boot_ok, struct Report *rep);

/* --- taking the volume for writing ---------------------------------- */
/*
 * Write_Begin checks that the undo file is safe and takes the volume away
 * from its filing system.  Write_End gives it back.
 *
 * The boot volume is the exception: programs have files open there and the
 * filing system remembers blocks that the repair has just changed.  So once
 * something was written it is NOT given back; rep->reboot tells the front
 * end to restart the machine (Plat_Reboot), and until then nothing can
 * write old contents over the repair.  Needs boot_ok, the user's consent.
 * keep_undo: the undo file is about to be made and must outlive the
 * restart, so not in RAM:.  no_undo: undo is not looked at.
 */
BOOL Write_Begin(const struct VolumeInfo *vi, const char *undo, BOOL no_undo, BOOL boot_ok, BOOL keep_undo,
                 struct Report *rep);
void Write_End(const struct VolumeInfo *vi, const struct BlockDev *bd, struct Report *rep);

#endif /* UNDO_H */
