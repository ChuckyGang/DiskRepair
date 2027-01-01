/*
 * pfs_repair.c - consistency check and in-place repair for PFS3.
 *
 * What it can put right:
 *   - an anode block that was overwritten or is unreadable.  PFS3 never
 *     changes a reserved block where it is: it writes a new copy and frees
 *     the old one, so older copies of the block are usually still on the
 *     disk.  The newest one is put back.
 *   - the data bitmap, the reserved bitmap and the free counts.
 *
 * The copy that is put back is OLDER than the rest of the volume, so
 * nothing in it is believed without proof.  The bitmaps are newer: a file
 * that depends on a restored block ("suspect") must have exactly as many
 * sectors as its size needs, all marked used, none belonging to another
 * file.  What fails:
 *   - is connected again when there is exactly one run of ownerless used
 *     sectors with the missing length, and no other file misses that many;
 *   - is cut to the part that did pass, otherwise.  The ownerless sectors
 *     then stay marked used: the lost contents are in there somewhere.
 * Anodes of the old copy that nothing uses any more are cleared, and so are
 * deldir entries that now name somebody else's anodes.
 *
 * Order of events: scan; restore the blocks; scan again, settling the
 * suspects; scan a third time, which must find nothing; bitmaps.  All of
 * it on the RAM overlay of pfs_core.c.  Any other damage, or anything
 * with two possible answers, ends the repair with the volume untouched.
 */
#include <exec/types.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <proto/exec.h>
#include "clib.h"
#include "fsmap_int.h"
#include "pfs_core.h"
#include "pfs_repair.h"
#include "undo.h"
#include "platform.h"
#include "locale_support.h"

#define MAXBAD 32
#define NONE   0xFFFFFFFFUL
#define SECT   512UL

struct BadAB  { ULONG seq, blk, copy, stamp; };
struct Susp   { ULONG an, size, blk, off; LONG type;
                ULONG have, miss, at, prev; BOOL broken; };
struct DbRef2 { ULONG blk, an; };

struct Chk {
    struct PfsVol *v;
    struct Report *rep;
    BOOL   quiet;               /* findings are counted, not reported */
    BOOL   fix;                 /* settle suspects on the overlay */
    BOOL   oom;
    UBYTE *b1;                  /* one reserved block */
    ULONG *dmap;                /* claimed data sectors, same bit order as v->bm */
    UBYTE *rmap;                /* claimed reserved blocks */
    UBYTE *amap;                /* claimed anodes */
    ULONG  nres, nseq;
    struct BadAB bad[MAXBAD];   ULONG nbad;
    ULONG  rest[MAXBAD], nrest; /* seqnrs of restored anode blocks; kept between scans */
    struct Susp *su;            ULONG nsu, capsu;
    struct DbRef2 *db;          ULONG ndb, capdb;  BOOL have_db;
    struct UStack todo;         /* anode, entry block, entry offset */
    struct UStack live;         /* directories visited */
    /* results */
    ULONG  files, dirs;
    ULONG  hard;                /* damage this repair has no answer for */
    ULONG  hit;                 /* files and directories behind a bad anode block */
    ULONG  lost, usedfree, lostres, resfree_used;
    ULONG  cut, found;
    char   name[112];
};

#define BIT(a, k)    ((a)[(k) >> 3] & (1 << ((k) & 7)))
#define SETBIT(a, k) ((a)[(k) >> 3] |= (UBYTE)(1 << ((k) & 7)))

static void put32(UBYTE *b, ULONG o, ULONG x)
{
    b[o] = (UBYTE)(x >> 24); b[o + 1] = (UBYTE)(x >> 16); b[o + 2] = (UBYTE)(x >> 8); b[o + 3] = (UBYTE)x;
}

static void *grow(struct Chk *c, void *old, ULONG n, ULONG *cap, ULONG recsize)
{
    ULONG ncap = *cap ? *cap * 2 : 64;
    void *p = AllocVec(ncap * recsize, MEMF_PUBLIC);
    if (!p) { c->oom = TRUE; return NULL; }
    if (old) { memcpy(p, old, n * recsize); FreeVec(old); }
    *cap = ncap;
    return p;
}

/* ------------------------------------------------------------------ */
/* who owns what                                                       */
/* ------------------------------------------------------------------ */

static BOOL res_used(const struct PfsVol *v, ULONG i)
{
    return (be32(v->root + SECT, 12 + 4 * (i / 32)) & (0x80000000UL >> (i % 32))) == 0;
}

static BOOL res_valid(const struct PfsVol *v, ULONG blk)
{
    return blk >= v->firstres + v->rblkcluster && blk + v->rescluster - 1 <= v->lastres &&
           (blk - v->firstres) % v->rescluster == 0;
}

static ULONG res_idx(const struct PfsVol *v, ULONG blk) { return (blk - v->firstres) / v->rescluster; }

static void hard_res(struct Chk *c, ULONG blk)
{
    c->hard++;
    if (!c->quiet) Rep_Add(c->rep, SEV_ERROR, GS(MSG_P_BAD_RESBLOCK), (unsigned long)blk);
}

/* A block the filesystem points to: inside the reserved area, and nobody
 * else's.  FALSE = already reported. */
static BOOL claim_res(struct Chk *c, ULONG blk)
{
    ULONG i;
    if (!res_valid(c->v, blk)) { hard_res(c, blk); return FALSE; }
    i = res_idx(c->v, blk);
    if (BIT(c->rmap, i)) { hard_res(c, blk); return FALSE; }
    SETBIT(c->rmap, i);
    if (!res_used(c->v, i)) c->resfree_used++;
    return TRUE;
}

/* claim it, read it into buf, check what it says it is */
static BOOL claim_read(struct Chk *c, ULONG blk, ULONG id, UBYTE *buf)
{
    if (!claim_res(c, blk)) return FALSE;
    if (pfs_res_read(c->v, blk, buf) && be16(buf, 0) == id) return TRUE;
    hard_res(c, blk);
    return FALSE;
}

static BOOL seq_of(const struct Chk *c, ULONG an, ULONG *seq, ULONG *idx)
{
    ULONG off;
    if (c->v->options & PFS_MODE_SPLITTED_ANODES) { *seq = an >> 16; off = an & 0xFFFF; }
    else { *seq = an / c->v->anodesperblock; off = an % c->v->anodesperblock; }
    if (*seq >= c->nseq || off >= c->v->anodesperblock) return FALSE;
    *idx = *seq * c->v->anodesperblock + off;
    return TRUE;
}

static ULONG anode_nr(const struct Chk *c, ULONG seq, ULONG off)
{
    return (c->v->options & PFS_MODE_SPLITTED_ANODES) ? (seq << 16) | off : seq * c->v->anodesperblock + off;
}

static BOOL an_claimed(const struct Chk *c, ULONG an)
{
    ULONG seq, i;
    return seq_of(c, an, &seq, &i) && BIT(c->amap, i);
}

static void an_claim(struct Chk *c, ULONG an)
{
    ULONG seq, i;
    if (seq_of(c, an, &seq, &i)) SETBIT(c->amap, i);
}

static BOOL is_rest(const struct Chk *c, ULONG an)
{
    ULONG seq, i;
    if (c->nrest == 0 || !seq_of(c, an, &seq, &i)) return FALSE;
    for (i = 0; i < c->nrest; i++) if (c->rest[i] == seq) return TRUE;
    return FALSE;
}

static BOOL is_bad(const struct Chk *c, ULONG an)
{
    ULONG seq, i;
    if (c->nbad == 0 || !seq_of(c, an, &seq, &i)) return FALSE;
    for (i = 0; i < c->nbad; i++) if (c->bad[i].seq == seq) return TRUE;
    return FALSE;
}

/* an anode that is in use (PFS3: blocknr 0 = free, ~0 = no data yet) */
static BOOL get_anode(struct Chk *c, ULONG an, ULONG *cs, ULONG *blk, ULONG *next)
{
    return pfs_get_anode(c->v, an, cs, blk, next) && *blk != 0;
}

#define DBIT(c, s) ((c)->dmap[((s) - (c)->v->bitmapstart) >> 5] & (0x80000000UL >> (((s) - (c)->v->bitmapstart) & 31)))

static void data_claim(struct Chk *c, ULONG s, ULONG n)
{
    ULONG i = s - c->v->bitmapstart;
    for (; n; n--, i++) c->dmap[i >> 5] |= 0x80000000UL >> (i & 31);
}

static BOOL data_range(const struct Chk *c, ULONG blk, ULONG cs)
{
    return blk >= c->v->bitmapstart && blk < c->v->disksize && cs <= c->v->disksize - blk;
}

/* ------------------------------------------------------------------ */
/* setup                                                               */
/* ------------------------------------------------------------------ */

static void chk_free(struct Chk *c)
{
    if (c->dmap) FreeVec(c->dmap);
    if (c->rmap) FreeVec(c->rmap);
    if (c->amap) FreeVec(c->amap);
    if (c->su)   FreeVec(c->su);
    if (c->db)   FreeVec(c->db);
    if (c->b1)   FreeVec(c->b1);
    ustack_free(&c->todo);
    ustack_free(&c->live);
    c->dmap = NULL; c->rmap = NULL; c->amap = NULL; c->su = NULL; c->db = NULL; c->b1 = NULL;
}

/* ready for a new scan; restored blocks and cut/found counts are kept */
static BOOL chk_reset(struct Chk *c)
{
    struct PfsVol *v = c->v;
    chk_free(c);
    c->nbad = c->nsu = c->capsu = c->ndb = c->capdb = c->nseq = 0;
    c->files = c->dirs = c->hard = c->hit = c->lost = c->usedfree = c->lostres = c->resfree_used = 0;
    c->have_db = FALSE;
    memset(&c->todo, 0, sizeof(c->todo));
    memset(&c->live, 0, sizeof(c->live));
    c->nres = (v->lastres - v->firstres + 1) / v->rescluster;
    c->b1   = (UBYTE *)AllocVec(v->resblksize, MEMF_PUBLIC);
    c->dmap = (ULONG *)AllocVec(v->bm_longs * 4, MEMF_PUBLIC | MEMF_CLEAR);
    c->rmap = (UBYTE *)AllocVec((c->nres + 7) / 8, MEMF_PUBLIC | MEMF_CLEAR);
    if (!c->b1 || !c->dmap || !c->rmap) { c->oom = TRUE; return FALSE; }
    pfs_flush_cache(v);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* the fixed structures: bitmaps, index, anode blocks                   */
/* ------------------------------------------------------------------ */

static void scan_index_block(struct Chk *c, ULONG nr, ULONG blk, int pass)
{
    struct PfsVol *v = c->v;
    ULONG k;
    if (pass == 0 && !claim_res(c, blk)) return;
    if (!pfs_get_index(v, nr)) { if (pass == 0) hard_res(c, blk); return; }
    for (k = 0; k < v->indexperblock; k++) {
        ULONG ab = be32(v->ibuf, 12 + 4 * k), seq = nr * v->indexperblock + k;
        if (!ab) continue;
        if (pass == 0) { if (seq >= c->nseq) c->nseq = seq + 1; continue; }
        if (res_valid(v, ab) && pfs_res_read(v, ab, c->b1) && be16(c->b1, 0) == PFS_ID_AB && be32(c->b1, 8) == seq) {
            claim_res(c, ab);
        } else if (c->nbad < MAXBAD) {
            c->bad[c->nbad].seq = seq; c->bad[c->nbad].blk = ab;
            c->bad[c->nbad].copy = c->bad[c->nbad].stamp = 0;
            c->nbad++;
        } else c->hard++;
    }
}

static BOOL scan_fixed(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i, n;
    int pass;

    for (i = 0; i < (v->rblkcluster + v->rescluster - 1) / v->rescluster; i++) SETBIT(c->rmap, i);
    if (v->options & PFS_MODE_EXTENSION) {
        if (!v->rext) hard_res(c, v->extension);
        else {
            claim_res(c, v->extension);
            if (be32(v->rext, 28)) { c->hard++; if (!c->quiet) Rep_Add(c->rep, SEV_ERROR, "%s", GS(MSG_P_POSTPONED)); }
        }
    }
    if (v->deldir_old) hard_res(c, v->deldir_old);
    n = (v->nbmb + v->indexperblock - 1) / v->indexperblock;
    for (i = 0; i < n; i++) claim_res(c, be32(v->root, 96 + 4 * i));
    for (i = 0; i < v->nbmb; i++) claim_res(c, v->bmb_key[i]);

    for (pass = 0; pass < 2; pass++) {
        if (v->options & PFS_MODE_SUPERINDEX) {
            for (i = 0; v->rext && i < 16; i++) {
                ULONG sb = be32(v->rext, 64 + 4 * i), k;
                if (!sb) continue;
                if (pass == 0 && !claim_res(c, sb)) continue;
                /* read the super block anew for each entry: b1 is in use below */
                for (k = 0; k < v->indexperblock; k++) {
                    ULONG ib;
                    if (k == 0 || v->sbuf_nr != i) {
                        if (!pfs_res_read(v, sb, v->sbuf) || be16(v->sbuf, 0) != PFS_ID_SB) {
                            v->sbuf_nr = NONE;
                            if (pass == 0) hard_res(c, sb);
                            break;
                        }
                        v->sbuf_nr = i;
                    }
                    ib = be32(v->sbuf, 12 + 4 * k);
                    if (ib) scan_index_block(c, i * v->indexperblock + k, ib, pass);
                }
            }
        } else {
            for (i = 0; i < 99; i++) {
                ULONG ib = be32(v->root, 116 + 4 * i);
                if (ib) scan_index_block(c, i, ib, pass);
            }
        }
        if (pass == 0) {
            if (c->nseq > 0xFFFF) { c->hard++; return FALSE; }
            c->amap = (UBYTE *)AllocVec((c->nseq * v->anodesperblock + 7) / 8 + 1, MEMF_PUBLIC | MEMF_CLEAR);
            if (!c->amap) { c->oom = TRUE; return FALSE; }
        }
    }
    return TRUE;
}

/* Read the whole reserved area once: older copies of the bad anode blocks,
 * and every directory block in use. */
static BOOL sweep(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i, k;
    if (c->have_db) return TRUE;
    for (i = 0; i < c->nres; i++) {
        ULONG blk = v->firstres + i * v->rescluster, id, stamp;
        if ((i & 63) == 0 && !Rep_Progress(c->rep, i, c->nres, GS(MSG_PROG_ORPHANS))) return FALSE;
        if (!res_valid(v, blk) || !pfs_res_read(v, blk, c->b1)) continue;
        id = be16(c->b1, 0); stamp = be32(c->b1, 4);
        if (id == PFS_ID_AB && stamp <= v->datestamp) {
            for (k = 0; k < c->nbad; k++)
                if (c->bad[k].seq == be32(c->b1, 8) && (!c->bad[k].copy || stamp > c->bad[k].stamp)) {
                    c->bad[k].copy = blk; c->bad[k].stamp = stamp;
                }
        } else if (id == PFS_ID_DB && res_used(v, i)) {
            if (c->ndb == c->capdb) {
                struct DbRef2 *n = (struct DbRef2 *)grow(c, c->db, c->ndb, &c->capdb, sizeof(struct DbRef2));
                if (!n) return FALSE;
                c->db = n;
            }
            c->db[c->ndb].blk = blk; c->db[c->ndb].an = be32(c->b1, 12);
            c->ndb++;
        }
    }
    c->have_db = TRUE;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* directories and files                                               */
/* ------------------------------------------------------------------ */

/* name of the directory entry at blk/off into c->name (uses b1) */
static const char *entry_name(struct Chk *c, ULONG blk, ULONG off)
{
    ULONG n = 0;
    if (blk && pfs_res_read(c->v, blk, c->b1)) {
        n = c->b1[off + 17];
        if (n > sizeof(c->name) - 1) n = sizeof(c->name) - 1;
        if (off + 18 + n > c->v->resblksize) n = 0;
        memcpy(c->name, c->b1 + off + 18, n);
    } else c->name[n++] = '/';
    c->name[n] = '\0';
    return c->name;
}

static void behind_bad(struct Chk *c, ULONG blk, ULONG off)
{
    c->hit++;
    if (!c->quiet) Rep_Add(c->rep, SEV_ERROR, GS(MSG_P_BEHIND_BAD), entry_name(c, blk, off));
}

static void hard_entry(struct Chk *c, ULONG blk, ULONG off)
{
    c->hard++;
    if (!c->quiet) Rep_Add(c->rep, SEV_ERROR, GS(MSG_P_BAD_CHAIN), entry_name(c, blk, off));
}

/* sectors a size needs */
static ULONG need_secs(ULONG size) { return size / SECT + (size % SECT != 0); }

static void do_file(struct Chk *c, ULONG an, LONG type, ULONG size, ULONG eblk, ULONG eoff)
{
    ULONG a, cs, blk, next, guard, tot = 0;
    BOOL  crossed = FALSE;

    c->files++;
    /* does anything in the chain come from a restored or a bad block? */
    for (a = an, guard = 0; a; a = next) {
        if (is_bad(c, a)) { behind_bad(c, eblk, eoff); break; }
        if (is_rest(c, a)) {
            struct Susp *s;
            if (c->nsu == c->capsu) {
                s = (struct Susp *)grow(c, c->su, c->nsu, &c->capsu, sizeof(struct Susp));
                if (!s) return;
                c->su = s;
            }
            s = &c->su[c->nsu++];
            memset(s, 0, sizeof(*s));
            s->an = an; s->size = size; s->blk = eblk; s->off = eoff; s->type = type;
            return;                                        /* settled after all others */
        }
        if (++guard > 1000000UL || !get_anode(c, a, &cs, &blk, &next)) { hard_entry(c, eblk, eoff); return; }
    }
    for (a = an; a && !is_bad(c, a); a = next) {
        if (!get_anode(c, a, &cs, &blk, &next)) return;
        if (an_claimed(c, a)) { hard_entry(c, eblk, eoff); return; }
        an_claim(c, a);
        if (cs == 0) continue;
        if (!data_range(c, blk, cs)) { hard_entry(c, eblk, eoff); return; }
        for (guard = 0; guard < cs; guard++) {
            if (DBIT(c, blk + guard)) crossed = TRUE;
            if (pfs_bm_isfree(c->v, blk + guard)) c->usedfree++;
        }
        data_claim(c, blk, cs);
        tot += cs;
    }
    if (a) return;                                         /* stopped at a bad block */
    if (crossed || (type == PFS_ST_FILE && tot < need_secs(size))) hard_entry(c, eblk, eoff);
}

/* link nodes (hard links): anodes of their own, not a data chain */
static void do_linknodes(struct Chk *c, const UBYTE *e, ULONG len, ULONG eblk, ULONG eoff)
{
    ULONG nl = e[17], cl, flags, a, cs, blk, next, guard = 0, hi = 0, lo = 0, p = len - 2;
    if (!(c->v->options & 4)) return;                      /* no extra fields */
    cl = 18 + nl < len ? e[18 + nl] : 0;
    if (((18 + nl + 1 + cl + 1) & ~1UL) + 2 > len) return;
    flags = be16(e, p);
    if (flags & 1) { p -= 2; hi = be16(e, p); }
    if (flags & 2) { p -= 2; lo = be16(e, p); }
    for (a = (hi << 16) | lo; a && guard++ < 10000; a = next) {
        if (is_bad(c, a)) { behind_bad(c, eblk, eoff); return; }
        if (is_rest(c, a) || !pfs_get_anode(c->v, a, &cs, &blk, &next)) { hard_entry(c, eblk, eoff); return; }
        an_claim(c, a);
    }
}

/* the directory block anode a of directory d must name; 0 = no single answer */
static ULONG find_dirblock(struct Chk *c, ULONG d)
{
    ULONG i, hit = 0;
    if (!sweep(c)) return 0;
    for (i = 0; i < c->ndb; i++)
        if (c->db[i].an == d && !BIT(c->rmap, res_idx(c->v, c->db[i].blk))) {
            if (hit) return 0;
            hit = c->db[i].blk;
        }
    return hit;
}

static void do_dirblock(struct Chk *c, ULONG blk)
{
    struct PfsVol *v = c->v;
    const UBYTE *db = v->dbuf;
    ULONG off;
    for (off = 20; off < v->resblksize && db[off]; ) {
        ULONG len = db[off], nl, an;
        LONG  type;
        if ((len & 1) || off + len > v->resblksize || len < 20 || 18 + (nl = db[off + 17]) > len || nl == 0) { hard_res(c, blk); return; }
        type = (LONG)(BYTE)db[off + 1];
        an   = be32(db, off + 2);
        switch (type) {
        case PFS_ST_USERDIR:
            if (!ustack_push(&c->todo, an) || !ustack_push(&c->todo, blk) || !ustack_push(&c->todo, off)) { c->oom = TRUE; return; }
            break;
        case PFS_ST_FILE: case PFS_ST_ROLLOVER: case PFS_ST_SOFTLINK:
            do_file(c, an, type, be32(db, off + 6), blk, off);
            break;
        case PFS_ST_LINKFILE: case PFS_ST_LINKDIR:
            break;
        default:
            hard_entry(c, blk, off);
        }
        do_linknodes(c, db + off, len, blk, off);
        off += len;
    }
}

static void do_dir(struct Chk *c, ULONG d, ULONG eblk, ULONG eoff)
{
    struct PfsVol *v = c->v;
    ULONG a, cs, blk, next, guard = 0;

    c->dirs++;
    if (!ustack_push(&c->live, d)) { c->oom = TRUE; return; }
    for (a = d; a; a = next) {
        BOOL used, ok;
        if (is_bad(c, a)) { behind_bad(c, eblk, eoff); return; }
        if (an_claimed(c, a) || ++guard > 100000UL) { hard_entry(c, eblk, eoff); return; }
        used = get_anode(c, a, &cs, &blk, &next);
        an_claim(c, a);
        ok = used && cs && res_valid(v, blk) && pfs_res_read(v, blk, v->dbuf) &&
             be16(v->dbuf, 0) == PFS_ID_DB && be32(v->dbuf, 12) == d;
        if (is_rest(c, a) && (!ok || !res_used(v, res_idx(v, blk)))) {
            /* the directory block has moved since the copy was made */
            blk = find_dirblock(c, d);
            if (!c->fix || !blk || !pfs_res_read(v, blk, v->dbuf)) { hard_entry(c, eblk, eoff); return; }
            if (!used) next = 0;
            if (!pfs_set_anode(v, a, 1, blk, next)) { c->oom = TRUE; return; }
            ok = TRUE;
        }
        if (!ok) { hard_entry(c, eblk, eoff); return; }
        if (!claim_res(c, blk)) return;
        do_dirblock(c, blk);
        if (c->oom) return;
    }
}

/* ------------------------------------------------------------------ */
/* suspects: files that depend on a restored anode block               */
/* ------------------------------------------------------------------ */

static void test_suspect(struct Chk *c, struct Susp *s)
{
    ULONG a, cs, blk, next, k, guard = 0, need = need_secs(s->size);
    s->have = s->at = s->prev = s->miss = 0;
    s->broken = FALSE;
    for (a = s->an; a; s->prev = a, a = next) {
        BOOL ok = ++guard < 1000000UL && !an_claimed(c, a) && get_anode(c, a, &cs, &blk, &next);
        if (ok && cs) {
            ok = data_range(c, blk, cs) && cs <= need - s->have;
            for (k = 0; ok && k < cs; k++)
                if (DBIT(c, blk + k) || pfs_bm_isfree(c->v, blk + k)) ok = FALSE;
        }
        if (!ok) { s->at = a; s->broken = TRUE; break; }
        an_claim(c, a);
        if (cs) data_claim(c, blk, cs);
        s->have += cs;
    }
    s->miss = need - s->have;
    if (s->miss) s->broken = TRUE;
}

/* the one run of ownerless used sectors that is exactly n long, else 0 */
static ULONG find_lost_run(const struct Chk *c, ULONG n)
{
    ULONG s, len = 0, hit = 0;
    for (s = c->v->bitmapstart; s <= c->v->disksize; s++) {
        if (s < c->v->disksize && !pfs_bm_isfree(c->v, s) && !DBIT(c, s)) { len++; continue; }
        if (len == n) { if (hit) return 0; hit = s - len; }
        len = 0;
    }
    return hit;
}

static BOOL set_size(struct Chk *c, const struct Susp *s, ULONG size)
{
    if (!pfs_res_read(c->v, s->blk, c->b1)) return FALSE;
    put32(c->b1, s->off + 6, size);
    return pfs_write_sectors(c->v, s->blk, c->v->rescluster, c->b1);
}

static void settle_suspects(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i, k;
    for (i = 0; i < c->nsu; i++) test_suspect(c, &c->su[i]);
    for (i = 0; i < c->nsu; i++) {
        struct Susp *s = &c->su[i];
        ULONG run = 0, cs, blk, next, twins = 0;
        if (!s->broken) continue;
        if (!c->fix || (s->type != PFS_ST_FILE)) { hard_entry(c, s->blk, s->off); continue; }
        /* The anode to rewrite must be one of the old copy's, and free or
         * out of date - never one that another file holds. */
        if (s->at && (!is_rest(c, s->at) || an_claimed(c, s->at))) {
            if (!s->prev || !is_rest(c, s->prev)) { hard_entry(c, s->blk, s->off); continue; }
            s->at = 0;
        }
        if (!s->at && !is_rest(c, s->prev)) { hard_entry(c, s->blk, s->off); continue; }

        for (k = 0; k < c->nsu; k++) if (c->su[k].broken && c->su[k].miss == s->miss) twins++;
        if (s->miss && twins == 1) run = find_lost_run(c, s->miss);
        if (run && !s->at) {                               /* the chain goes on in an anode the copy does not link */
            ULONG seq, ix, o;
            seq_of(c, s->prev, &seq, &ix);
            for (o = 0; o < v->anodesperblock; o++) {
                ULONG a = anode_nr(c, seq, o);
                if (a < PFS_ANODE_USERFIRST || an_claimed(c, a)) continue;
                if (pfs_get_anode(v, a, &cs, &blk, &next) && blk == 0) { s->at = a; break; }
            }
            if (!s->at || !pfs_get_anode(v, s->prev, &cs, &blk, &next) ||
                !pfs_set_anode(v, s->prev, cs, blk, s->at)) { hard_entry(c, s->blk, s->off); continue; }
        }
        if (run || (s->at && s->miss == 0)) {
            /* an empty file's anode needs no proof: it has no contents */
            if (!pfs_set_anode(v, s->at, s->miss, run ? run : NONE, 0)) { c->oom = TRUE; return; }
            an_claim(c, s->at);
            if (run) {
                data_claim(c, run, s->miss);
                c->found++;
                Rep_Add(c->rep, SEV_FIX, GS(MSG_FIXP_FOUND), entry_name(c, s->blk, s->off),
                        (unsigned long)s->miss, (unsigned long)run);
            }
        } else {
            BOOL ok;
            if (s->at) { ok = pfs_set_anode(v, s->at, 0, NONE, 0); an_claim(c, s->at); }
            else ok = pfs_get_anode(v, s->prev, &cs, &blk, &next) && pfs_set_anode(v, s->prev, cs, blk, 0);
            if (s->miss) {
                ok = ok && set_size(c, s, s->have * SECT);
                c->cut++;
                Rep_Add(c->rep, SEV_FIX, GS(MSG_FIXP_CUT), entry_name(c, s->blk, s->off),
                        (unsigned long)(s->have * SECT), (unsigned long)s->size);
            }
            if (!ok) { c->oom = TRUE; return; }
        }
        s->broken = FALSE;
    }
}

/* ------------------------------------------------------------------ */
/* deleted files, leftovers                                            */
/* ------------------------------------------------------------------ */

static void scan_deldir(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG ndd = v->rext ? be16(v->rext, 54) : 0, i, e;
    if (ndd > 32) ndd = 32;
    for (i = 0; i < ndd; i++) {
        ULONG dd = be32(v->rext, 144 + 4 * i);
        BOOL  changed = FALSE;
        if (!dd || !claim_read(c, dd, PFS_ID_DD, v->dbuf)) continue;
        for (e = 0; e < 31; e++) {
            ULONG o = 32 + 32 * e, a, an = be32(v->dbuf, o), cs, blk, next, guard;
            BOOL  ok = TRUE, rest = FALSE, bad = FALSE;
            for (a = an, guard = 0; a && guard++ < 100000UL; a = next) {
                if (is_bad(c, a)) { bad = TRUE; break; }
                if (is_rest(c, a)) rest = TRUE;
                if (an_claimed(c, a) || !get_anode(c, a, &cs, &blk, &next)) { ok = FALSE; break; }
            }
            if (bad) continue;
            if (!ok && rest) {
                if (!c->fix) { c->hard++; continue; }
                put32(v->dbuf, o, 0);
                changed = TRUE;
                continue;
            }
            for (a = an, guard = 0; ok && a && guard++ < 100000UL; a = next) {
                an_claim(c, a);
                if (!pfs_get_anode(v, a, &cs, &blk, &next)) break;
            }
        }
        if (changed && !pfs_write_sectors(v, dd, v->rescluster, v->dbuf)) c->oom = TRUE;
    }
}

/* anodes of the old copies that nothing uses any more */
static void clear_stale_anodes(struct Chk *c)
{
    ULONG i, o, cs, blk, next;
    for (i = 0; i < c->nrest; i++)
        for (o = 0; o < c->v->anodesperblock; o++) {
            ULONG a = anode_nr(c, c->rest[i], o);
            if (a < PFS_ANODE_USERFIRST || an_claimed(c, a)) continue;
            if (!pfs_get_anode(c->v, a, &cs, &blk, &next) || (cs | blk | next) == 0) continue;
            if (!pfs_set_anode(c->v, a, 0, 0, 0)) c->oom = TRUE;
        }
}

/* Does the directory block in b1 list something that is reached in no
 * other way?  An old copy of a directory block does not: what it lists is
 * still in the newer block, deleted, or its anode is free again. */
static BOOL has_unreached(struct Chk *c)
{
    ULONG off, cs, blk, next;
    for (off = 20; off + 20 <= c->v->resblksize && c->b1[off] >= 20; off += c->b1[off]) {
        ULONG an = be32(c->b1, off + 2);
        if (get_anode(c, an, &cs, &blk, &next) && !an_claimed(c, an)) return TRUE;
    }
    return FALSE;
}

static void leftovers(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i, k;
    for (i = 0; i < c->nres; i++) {
        ULONG blk = v->firstres + i * v->rescluster;
        if (!res_used(v, i) || BIT(c->rmap, i)) continue;
        for (k = 0; k < c->nbad; k++) if (c->bad[k].blk == blk) break;
        if (k < c->nbad) continue;
        c->lostres++;
        /* a block of a directory that is there, but not in its chain: files
         * may be in it, so this is no garbage */
        if (c->nbad == 0 && pfs_res_read(v, blk, c->b1) && be16(c->b1, 0) == PFS_ID_DB)
            for (k = 0; k < c->live.n; k++)
                if (c->live.v[k] == be32(c->b1, 12)) { if (has_unreached(c)) hard_res(c, blk); break; }
    }
    for (i = 0; i < v->bm_longs; i++) {
        ULONG w = ~v->bm[i] & ~c->dmap[i], base = i * 32, b, span = v->disksize - v->bitmapstart;
        if (!w) continue;
        for (b = 0; b < 32 && base + b < span; b++) if (w & (0x80000000UL >> b)) c->lost++;
    }
}

/* One scan.  FALSE: aborted or out of memory. */
static BOOL scan(struct Chk *c)
{
    ULONG i;
    if (!chk_reset(c) || !scan_fixed(c)) return FALSE;
    if (c->nbad) {
        if (!sweep(c)) return FALSE;
        for (i = 0; i < c->nbad; i++) {
            if (c->quiet) continue;
            if (c->bad[i].copy) Rep_Add(c->rep, SEV_ERROR, GS(MSG_P_BAD_ANODEBLOCK), (unsigned long)c->bad[i].seq,
                                        (unsigned long)c->bad[i].blk, (unsigned long)c->bad[i].copy);
            else Rep_Add(c->rep, SEV_ERROR, GS(MSG_P_BAD_ANODEBLOCK_NC), (unsigned long)c->bad[i].seq,
                         (unsigned long)c->bad[i].blk);
        }
    }
    if (!ustack_push(&c->todo, PFS_ANODE_ROOTDIR) || !ustack_push(&c->todo, 0) || !ustack_push(&c->todo, 0)) { c->oom = TRUE; return FALSE; }
    while (c->todo.n && !c->oom) {
        ULONG off = c->todo.v[--c->todo.n], blk = c->todo.v[--c->todo.n], an = c->todo.v[--c->todo.n];
        if (!Rep_Progress(c->rep, c->dirs, c->dirs + c->todo.n / 3 + 1, GS(MSG_PROG_TREE))) return FALSE;
        do_dir(c, an, blk, off);
    }
    if (!c->oom) settle_suspects(c);
    if (!c->oom) scan_deldir(c);
    if (!c->oom && c->fix) clear_stale_anodes(c);
    if (!c->oom) leftovers(c);
    return !c->oom && !c->rep->aborted;
}

/* ------------------------------------------------------------------ */
/* check                                                               */
/* ------------------------------------------------------------------ */

static ULONG count_resfree(const struct Chk *c)
{
    ULONG i, n = 0;
    for (i = 0; i < c->nres; i++) if (!res_used(c->v, i)) n++;
    return n;
}

static void report_maps(struct Chk *c)
{
    struct Report *rep = c->rep;
    if (c->usedfree) Rep_Add(rep, SEV_ERROR, GS(MSG_P_USED_FREE), (unsigned long)c->usedfree);
    if (c->resfree_used) Rep_Add(rep, SEV_ERROR, GS(MSG_P_RES_USED_FREE), (unsigned long)c->resfree_used);
    if (c->lost) Rep_Add(rep, SEV_WARN, GS(MSG_M_UNKNOWN), (unsigned long)c->lost);
    if (c->lostres) Rep_Add(rep, SEV_WARN, GS(MSG_P_LOSTRES), (unsigned long)c->lostres);
    if (c->v->blocksfree != c->v->free_blocks || c->v->reserved_free != count_resfree(c))
        Rep_Add(rep, SEV_WARN, "%s", GS(MSG_P_FREECOUNT));
}

/* open, and read the two bitmaps every later step leans on */
static BOOL open_vol(struct PfsVol *v, struct BlockDev *bd, const struct VolumeInfo *vi, struct Report *rep)
{
    BOOL ok = vi->sector_size == SECT && pfs_open(v, bd, vi);
    if (ok && be16(v->root, SECT) != PFS_ID_BM) { strncpy(v->err, "reserved bitmap not found", sizeof(v->err) - 1); ok = FALSE; }
    if (ok && (v->lastres - v->firstres + 1) / v->rescluster > (v->rblkcluster * SECT - SECT - 12) * 8) {
        strncpy(v->err, "reserved bitmap too small", sizeof(v->err) - 1); ok = FALSE;
    }
    if (ok && !pfs_bm_load(v)) ok = FALSE;
    if (!ok) Rep_Add(rep, SEV_FATAL, GS(MSG_M_UNREADABLE), v->err);
    return ok;
}

LONG PfsCheck_Run(struct BlockDev *bd, const struct VolumeInfo *vi, struct Report *rep)
{
    struct PfsVol v;
    struct Chk    c;
    LONG rc = RETURN_FAIL;

    memset(&v, 0, sizeof(v));
    memset(&c, 0, sizeof(c));
    c.v = &v; c.rep = rep;
    if (open_vol(&v, bd, vi, rep)) {
        if (scan(&c)) {
            ULONG span = v.disksize - v.bitmapstart;
            report_maps(&c);
            Rep_Add(rep, SEV_INFO, GS(MSG_M_SUMMARY), (unsigned long)c.dirs, (unsigned long)c.files,
                    (unsigned long)(span - v.free_blocks), (unsigned long)span);
            rc = rep->count[SEV_ERROR] ? RETURN_ERROR : rep->count[SEV_WARN] ? RETURN_WARN : RETURN_OK;
        } else if (rep->aborted) rc = RETURN_WARN;
        else Rep_Add(rep, SEV_FATAL, "%s", GS(MSG_OUT_OF_MEMORY));
    }
    chk_free(&c);
    pfs_close(&v);
    return rc;
}

/* ------------------------------------------------------------------ */
/* repair                                                              */
/* ------------------------------------------------------------------ */

static BOOL restore_blocks(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i;
    for (i = 0; i < c->nbad; i++) {
        struct BadAB *b = &c->bad[i];
        if (!b->copy || !res_valid(v, b->blk) || BIT(c->rmap, res_idx(v, b->blk))) return FALSE;
        if (!pfs_res_read(v, b->copy, c->b1)) return FALSE;
        put32(c->b1, 4, v->datestamp);
        if (!pfs_write_sectors(v, b->blk, v->rescluster, c->b1)) return FALSE;
        c->rest[c->nrest++] = b->seq;
        Rep_Add(c->rep, SEV_FIX, GS(MSG_FIXP_ANODEBLOCK), (unsigned long)b->seq, (unsigned long)b->copy,
                (unsigned long)(v->datestamp - b->stamp));
    }
    return TRUE;
}

/* Both bitmaps and the free counts from the claims of a clean scan. */
static BOOL write_maps(struct Chk *c)
{
    struct PfsVol *v = c->v;
    ULONG i, b, span = v->disksize - v->bitmapstart, used, oldfree = v->blocksfree, oldres = v->reserved_free;
    UBYTE *bm = v->root + SECT;
    BOOL changed = FALSE;

    for (i = 0; i < v->bm_longs; i++) {
        ULONG want = ~c->dmap[i], diff;
        if (c->cut) want &= v->bm[i];                      /* keep ownerless sectors out of use */
        diff = want ^ v->bm[i];
        if (!diff) continue;
        for (b = 0; b < 32 && i * 32 + b < span; b++)
            if (diff & (0x80000000UL >> b)) {
                pfs_bm_set(v, v->bitmapstart + i * 32 + b, (want & (0x80000000UL >> b)) != 0);
                changed = TRUE;
            }
    }
    if (!pfs_bm_flush(v)) return FALSE;
    for (i = 0; i < c->nres; i++) {
        ULONG o = 12 + 4 * (i / 32), bit = 0x80000000UL >> (i % 32), w = be32(bm, o);
        used = BIT(c->rmap, i) != 0;
        if (used == ((w & bit) == 0)) continue;
        put32(bm, o, used ? w & ~bit : w | bit);
        changed = TRUE;
    }
    v->blocksfree = v->free_blocks;
    v->reserved_free = count_resfree(c);
    put32(v->root, 68, v->blocksfree);
    put32(v->root, 60, v->reserved_free);
    if (v->blocksfree != oldfree || v->reserved_free != oldres) changed = TRUE;
    if (!pfs_write_sectors(v, 2, v->rblkcluster, v->root)) return FALSE;
    if (changed) Rep_Add(c->rep, SEV_FIX, "%s", GS(MSG_FIXP_MAPS));
    if (c->cut && c->lost) Rep_Add(c->rep, SEV_WARN, GS(MSG_P_LOST_KEPT), (unsigned long)c->lost);
    return TRUE;
}

static BOOL undo_get(void *ud, ULONG i, ULONG *blk, const UBYTE **orig)
{
    return pfs_ovl_get((const struct PfsVol *)ud, i, blk, orig, NULL);
}

static LONG commit(struct PfsVol *v, struct BlockDev *bd, const struct VolumeInfo *vi,
                   const char *undo, struct Report *rep)
{
    ULONG n = pfs_ovl_count(v), i, blk;
    const UBYTE *now;
    char err[160];
    int  pass;

    err[0] = '\0';
    if (undo && !Undo_Write(undo, vi, vi->num_blocks, SECT, n, undo_get, v, err, sizeof(err))) {
        Rep_Add(rep, SEV_FATAL, "%s", err);
        return RETURN_FAIL;
    }
    BlockDev_ArmWrites(bd);
    for (pass = 0; pass < 2; pass++)                       /* the rootblock cluster goes last */
        for (i = 0; i < n; i++) {
            pfs_ovl_get(v, i, &blk, NULL, &now);
            if ((blk < 2 + v->rblkcluster) != (pass == 1)) continue;
            if (!BlockDev_WriteBlocks(bd, v->part_start + blk, 1, now)) {
                if (undo) Rep_Add(rep, SEV_FATAL, GS(MSG_R_WRITE_FAILED), (unsigned long)blk, undo);
                else Rep_Add(rep, SEV_FATAL, GS(MSG_N_WRITE_FAILED), (unsigned long)blk);
                BlockDev_Update(bd);
                return RETURN_ERROR;
            }
        }
    BlockDev_Update(bd);
    if (undo) Rep_Add(rep, SEV_INFO, GS(MSG_R_DONE), (unsigned long)n, undo);
    else Rep_Add(rep, SEV_INFO, GS(MSG_N_DONE), (unsigned long)n);
    return RETURN_OK;
}

LONG PfsRepair_Run(struct BlockDev *bd, const struct VolumeInfo *vi,
                   const struct RepairOpts *opts, struct Report *rep)
{
    struct PfsVol v;
    struct Chk    c;
    LONG rc = RETURN_FAIL;
    BOOL inhibited = FALSE;
    ULONG n;

    memset(&v, 0, sizeof(v));
    memset(&c, 0, sizeof(c));
    c.v = &v; c.rep = rep;
    if (!opts->dry) {
        if (!Write_Begin(vi, opts->undo_path, opts->no_undo, opts->boot_ok, TRUE, rep)) goto out;
        inhibited = TRUE;
    }
    if (!open_vol(&v, bd, vi, rep)) goto out;
    if (!pfs_ovl_begin(&v)) { c.oom = TRUE; goto out; }

    if (!scan(&c)) goto out;
    report_maps(&c);
    if (c.hard) goto unresolved;
    if (c.nbad) {
        if (!restore_blocks(&c)) goto unresolved;
        c.quiet = TRUE;
        c.fix = TRUE;
        if (!scan(&c)) goto out;
        if (c.hard || c.nbad) goto unresolved;
        c.fix = FALSE;
        if (!scan(&c)) goto out;
        if (c.hard || c.nbad || c.hit) goto unresolved;
    }
    if (!write_maps(&c)) { Rep_Add(rep, SEV_ERROR, "%s", GS(MSG_R_BITMAP_BLOCKS)); goto out; }

    pfs_ovl_prune(&v);
    n = pfs_ovl_count(&v);
    if (n == 0) { Rep_Add(rep, SEV_INFO, "%s", GS(MSG_R_NOTHING)); rc = RETURN_OK; }
    else if (opts->dry) { Rep_Add(rep, SEV_INFO, GS(MSG_R_DRY_SUMMARY), (unsigned long)n); rc = RETURN_WARN; }
    else {
        rc = commit(&v, bd, vi, opts->no_undo ? NULL : opts->undo_path, rep);
        if (rc == RETURN_ERROR) {                          /* half written: not "untouched" */
            rc = RETURN_FAIL;
            goto close;
        }
    }
    goto out;

unresolved:
    Rep_Add(rep, SEV_ERROR, "%s", GS(MSG_R_UNRESOLVED));
out:
    if (c.oom) Rep_Add(rep, SEV_FATAL, "%s", GS(MSG_OUT_OF_MEMORY));
    if (rc == RETURN_FAIL && !rep->aborted) Rep_Add(rep, SEV_INFO, "%s", GS(MSG_R_UNTOUCHED));
close:
    chk_free(&c);
    pfs_close(&v);
    if (inhibited) Write_End(vi, bd, rep);
    return rc;
}
