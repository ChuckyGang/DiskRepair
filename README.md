# DiskRepair

Checks Amiga filesystems, repairs them in place, or copies what can still be
read to another place. For AmigaOS 2.04+ (Kickstart v37), with a Linux build
of the same code that works on disk images and raw disks.

**Experimental.** This is a test project. It has passed every test described
below, but it has not yet met a disk damaged by real life. If the data
matters: rescue first, repair second.

## Download

**[Latest build (prototype)](https://github.com/ChuckyGang/DiskRepair)** — including the executable, a bootable ADF, a native Linux CLI binary, and the Linux GUI binary. Click **Releases** on that page, then **Assets**, to see the downloadable files.

## What it does

| | OFS / FFS (DOS\0 - DOS\5) | PFS3 | SFS |
|---|---|---|---|
| Check (read-only) | yes | yes | basic |
| Rescue to another path | yes | yes | yes (SFS\0) |
| Undelete to another path | yes, also after a quick format | the files in PFS3's deldir | the files in SFS's `.recycled` |
| Repair in place | yes (directories on DOS\4/5: not yet) | overwritten anode blocks, bitmaps | not yet |

Long-filename FFS (DOS\6, DOS\7) is refused for now.

**Check** walks everything reachable from the root, verifies every header,
hash chain, extension chain and the bitmap, and reports what is wrong.
`LOST` additionally reads the rest of the volume for file and directory
headers nothing points to; `DEEP` reads every data block.

**Rescue** never writes to the damaged volume. It copies the directory tree
to a path you give, then everything it found outside the tree into
`Lost+Found` (and, with `DELETED`, deleted files that are still on the disk
into `Deleted`). It works without a root block. A file with unreadable or
missing blocks is still copied and listed as incomplete.

**Undelete** copies only the deleted files that are still on the disk to a
path you give, in the directories they were in. Nothing is written to the
volume. The same function is the **unformat**: a quick format only writes a
new root block and bitmap, so everything the volume held before counts as
deleted and comes out with its directory tree. Files whose blocks have been
reused since are copied too, with a warning.

On **PFS3** a directory is put together from its anode chain and, when that
is broken, from the directory blocks themselves (each one names its
directory). Directory blocks nothing leads to become `Lost+Found/Dir_<n>` -
the name of a lost directory is gone with the entry that pointed to it.
**SFS** works the same way with its object containers. Deleted files are
what the filesystem itself still keeps: PFS3's deldir (names only, no
directories) and SFS's recycled directory.

**Repair in place** follows one rule: *nothing is written unless the result
passes the check.* The whole repair is worked out on a copy of the affected
blocks in memory and checked again there. Only then are the original blocks
saved to an undo file (which must be on another volume) and the new ones
written. If the repair cannot reach a consistent state - unreadable blocks,
no root block, damaged bitmap pointers - the volume is left exactly as it
was and the answer is "rescue instead".

What a repair changes: hash chain and parent pointers, a `Lost+Found`
directory, the bitmap. It never overwrites file data and never erases a
header, so anything it has to take out of a directory (a file whose block
list is broken) is still there for a later rescue run. `UNDO` puts the saved
blocks back.

**Repair in place on PFS3** handles an anode block (where PFS3 keeps the
block lists of its files) that was overwritten, plus wrong bitmaps and free
counts. PFS3 writes every changed block to a new place, so an older copy of
the lost one is usually still on the disk and is put back. Because that copy
is older than the rest, every file that depends on it is checked against its
size and the bitmap. A file the copy does not know yet is connected again
when exactly one run of ownerless blocks has the right length (it is
reported: please look at that file), and cut to the part that is certain
otherwise. Any other damage is refused: rescue instead.

One way to get such damage: the same disk image open in two emulators, or in
an emulator and something else, at the same time.

**The boot disk** can be repaired in place too, after an extra warning (from
a script: `REPAIR FORCE BOOT`). Close all other programs first. The disk is
locked during the work, and once something has been written it stays locked
until the Amiga restarts, which DiskRepair does by itself: otherwise the
filing system could write old blocks from its memory over the repair. The
undo file must be on another disk, and not in RAM:. An Amiga with no other
disk can be repaired without an undo file (`NOUNDO`, or the button in the
window); such a repair cannot be taken back.

## Usage (Amiga)

Started from Workbench, or from a Shell without arguments, it opens a window.
With arguments it is a Shell command:

    DiskRepair LIST                               the partitions
    DiskRepair DH1:                               check DH1: (read-only)
    DiskRepair DH1: DEEP LOST                     ... read all data, search for lost files
    DiskRepair DH1: RESCUE=Work:Saved             copy everything readable to Work:Saved
    DiskRepair DH1: RESCUE=Work:Saved DELETED     ... including deleted files
    DiskRepair DH1: UNDELETE=Work:Back            copy only deleted files (also after a quick format)
    DiskRepair DH1: DRYRUN                        show what a repair would do
    DiskRepair DH1: REPAIR UNDOFILE=Work:dh1.undo repair in place (asks for YES)
    DiskRepair DH1: UNDO UNDOFILE=Work:dh1.undo   put the old blocks back
    DiskRepair IMAGE=disk.hdf PART=DH1 ...        the same on a disk image file
    DiskRepair DISKS                              the partitions of all disks, also those not mounted
    DiskRepair DEVICE=scsi.device UNIT=1 LIST     the partitions in the RDB of one disk
    DiskRepair DEVICE=scsi.device UNIT=1 PART=DH3 ...   work on one of them

**Partitions that are not mounted.** The list normally shows what the running
system has mounted. A partition the system did not mount - no handler for its
filesystem, marked "do not mount", machine booted from a floppy - is not in
it. *All disks* in the window (`DISKS` in the Shell) asks every disk driver
for its disks and reads each partition table (RDB), and lists those
partitions as "not mounted"; they can be checked, rescued and repaired like
the others. This needs a readable RDB: a disk whose partition table itself is
gone has to be given a new one first (AmiPart can search for lost partitions).

Return codes: 0 clean, 5 warnings, 10 damaged, 20 failed.

The boot volume can be checked and rescued from, but not repaired in place
while the system runs from it. `make adf` builds a bootable floppy image
with DiskRepair on it for that.

## Usage (Linux)

    host/diskrepair IMAGE=disk.hdf LIST
    host/diskrepair IMAGE=disk.hdf PART=DH1 LOST
    host/diskrepair IMAGE=disk.hdf PART=DH1 RESCUE=/tmp/saved DELETED
    host/diskrepair IMAGE=/dev/sdX PART=DH0 DRYRUN        (raw disk, needs root)
    host/diskrepair-gui                                   the window
    host/diskrepair-gui disk.hdf                          the window, on that image

Rescued file names are converted from Latin-1 to UTF-8. Protection bits and
file comments, which Linux has no place for, are listed in
`DiskRepair-attributes.txt` in the destination.

The Linux window is the Amiga window: the same `src/gui.c`, running on a
small Intuition/GadTools layer over SDL2 (`host/gui/`, shared with AmiPart).

## Building

    make                Amiga binary out/DiskRepair (Bartman or Bebbo toolchain, auto-detected)
    make linux          host/diskrepair        (plain gcc, no dependencies)
    make linux-gui      host/diskrepair-gui    (needs libsdl2-dev)
    make adf            bootable floppy image  (needs xdftool from amitools)

The Amiga program needs only what is in ROM (exec, dos, intuition, graphics,
gadtools) plus, optionally, locale.library for translations and asl.library
for the "Image..." file requester.

## Translations

All texts are in `catalogs/DiskRepair.cd`; see `catalogs/README.txt`.

## Tests

    python3 test/repairtest.py all --fuzz 150     damage scenarios + random damage, FFS/OFS/DOS\3
    python3 test/handlertest.py                   repaired images through the real FastFileSystem
    python3 test/guitest.py                       the window does what the CLI does (headless)
    python3 test/pfsrepairtest.py                 PFS3 repair, on volumes made and used again by the real pfs3aio

`repairtest.py` damages a pristine image in known ways (bitmap, hash chains,
headers, directories, the root block, data pointers, extension blocks,
cross-links, deleted files) and with random garbage, then runs check, rescue,
dry run, repair and undo on each. It verifies the result with
`test/ffsimg.py`, an independent reader written for the purpose - not with
the code under test. Every repair must either validate clean or leave the
image untouched, and undo must bring the damaged image back bit for bit.

`handlertest.py` asks the real judge: after a repair, the original
FastFileSystem (through amifuse) has to list the volume, write a new file to
it and read files back, and the volume has to be clean afterwards.

Tried by hand in Amiberry: the Amiga window, and repairs of a mounted second
drive and of the boot disk itself (PFS3 and FFS).

Not tested yet: real hardware, block sizes other than 512 bytes, and above all disks damaged by something other than
these tests. Images of really broken disks are very welcome.

## Layout

    src/ffs.c           OFS/FFS access that trusts nothing; block overlay for repairs
    src/ffs_scan.c      the consistency scan check, repair and rescue start from
    src/ffs_repair.c    in-place repair on the overlay, bitmap rebuild, commit
    src/ffs_rescue.c    copy to another path
    src/undo.c          the undo file
    src/fscheck.c       dispatch per filesystem (what front ends call)
    src/pfs_core.c, pfs_repair.c       PFS3 access with a RAM overlay, check and repair in place
    src/sfs_map.c, pfs_map.c, fsmap.c  SFS / PFS3 structure walk (block map)
    src/pfs_rescue.c, sfs_rescue.c, resc_common.c   PFS3 / SFS rescue and undelete
    src/cli.c, gui.c    the two front ends
    src/platform_amiga.c, host/host_platform.c   inhibit, rescue destination
    host/               Linux build: AmigaOS shim, ReadArgs, SDL2 GUI layer
    test/               the harnesses above

## Licence

MIT, see LICENSE.
