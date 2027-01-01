#!/usr/bin/env python3
"""Independent PFS3 reader: full consistency report of a partition in an RDB
image.  Shares no code with DiskRepair, so it can judge its repairs.
usage: pfsimg.py image [partition-index]    exit 0 = consistent"""
import struct, sys
from collections import Counter, defaultdict
ROOT = 5
def u32(b, o): return struct.unpack_from('>I', b, o)[0]
def u16(b, o): return struct.unpack_from('>H', b, o)[0]

class Pfs:
    def __init__(s, data, start=0, n=None):
        s.d, s.start = data, start
        s.n = n if n is not None else len(data) // 512 - start
        r = s.sec(2, 1)
        assert r[:3] in (b'PFS', b'AFS'), 'no PFS rootblock'
        s.opt, s.stamp = u32(r, 4), u32(r, 8)
        s.name = r[21:21 + r[20]].decode('latin-1')
        s.lastres, s.firstres, s.resfree = u32(r, 52), u32(r, 56), u32(r, 60)
        s.rbs, s.rbc, s.free = u16(r, 64), u16(r, 66), u32(r, 68)
        s.alwaysfree = u32(r, 72)
        s.disksize, s.ext = u32(r, 84), u32(r, 88)
        s.rc = s.rbs // 512
        s.root = s.sec(2, s.rbc)
        s.bs = s.lastres + 1
        s.ipb, s.apb = (s.rbs - 12) // 4, (s.rbs - 16) // 12
        s.errs, s.res = [], defaultdict(list)      # reserved block -> owners
        s.data = {}                                 # data sector -> owner anode
        s.anode_owner = defaultdict(list)
        s.entries = []; s.deldir_live = []; s.links = []
    def sec(s, a, n): return s.d[(s.start + a) * 512:(s.start + a + n) * 512]
    def err(s, *a): s.errs.append(' '.join(str(x) for x in a))
    def rb(s, nr, kind, who):
        """read reserved block, claim it, check its id"""
        if nr < s.firstres or nr > s.lastres or (nr - s.firstres) % s.rc:
            s.err(who, 'points outside the reserved area:', nr); return None
        s.res[nr].append(who)
        if len(s.res[nr]) > 1: s.err('reserved block', nr, 'used twice:', s.res[nr])
        b = s.sec(nr, s.rc)
        if b[:2] != kind: s.err(who, 'block', nr, 'has id', b[:2], 'expected', kind); return None
        if u32(b, 4) > s.stamp: s.err(who, 'block', nr, 'is newer than the rootblock', u32(b, 4), s.stamp)
        return b
    def load(s):
        s.rext = s.rb(s.ext, b'EX', 'rootblock extension') if s.opt & 32 else None
        s.ab = {}                                   # seq -> (blk, bytes)
        idx = []
        if s.opt & 128:
            for i in range(16):
                p = u32(s.rext, 64 + 4 * i)
                if not p: continue
                sb = s.rb(p, b'SB', 'super %d' % i)
                if sb: idx += [(i * s.ipb + j, u32(sb, 12 + 4 * j)) for j in range(s.ipb) if u32(sb, 12 + 4 * j)]
        else: idx = [(i, u32(s.root, 116 + 4 * i)) for i in range(99) if u32(s.root, 116 + 4 * i)]
        for nr, p in idx:
            ib = s.rb(p, b'IB', 'anode index %d' % nr)
            if not ib: continue
            for j in range(s.ipb):
                q = u32(ib, 12 + 4 * j)
                if not q: continue
                b = s.rb(q, b'AB', 'anode block %d' % (nr * s.ipb + j))
                if b:
                    s.ab[nr * s.ipb + j] = (q, b)
                    if u32(b, 8) != nr * s.ipb + j: s.err('anode block', q, 'seqnr', u32(b, 8), 'expected', nr * s.ipb + j)
        nbits = s.disksize - s.bs
        lpb = s.rbs // 4 - 3
        nb = (nbits + 31) // 32; nb = (nb + lpb - 1) // lpb
        s.bits = bytearray(); mi = {}
        for q in range(nb):
            m = q // s.ipb
            if m not in mi: mi[m] = s.rb(u32(s.root, 96 + 4 * m), b'MI', 'bitmap index %d' % m)
            b = s.rb(u32(mi[m], 12 + 4 * (q % s.ipb)), b'BM', 'bitmap %d' % q) if mi[m] else None
            s.bits += b[12:12 + lpb * 4] if b else bytes(lpb * 4)
    def isfree(s, k): i = k - s.bs; return bool(s.bits[i >> 3] & (0x80 >> (i & 7)))
    def anode(s, a):
        q, o = (a >> 16, a & 65535) if s.opt & 2 else divmod(a, s.apb)
        if o >= s.apb or q not in s.ab: return None
        return struct.unpack_from('>III', s.ab[q][1], 16 + 12 * o)
    def chain(s, a, who):
        out, first = [], a
        seen = set()
        while a:
            if a in seen: s.err(who, 'anode chain loops at %x' % a); break
            seen.add(a)
            n = s.anode(a)
            if n is None: s.err(who, 'anode %x (chain %x) unreachable' % (a, first)); break
            if n[1] == 0: s.err(who, 'anode %x (chain %x) is a FREE anode' % (a, first)); break
            s.anode_owner[a].append(who)
            if len(s.anode_owner[a]) > 1: s.err('anode %x used twice:' % a, s.anode_owner[a])
            out.append((a,) + n); a = n[2]
        return out
    def walk(s):
        todo, done = [(ROOT, '', 0)], set()
        while todo:
            d, path, parent = todo.pop()
            if d in done: s.err('directory anode %x reached twice' % d, path); continue
            done.add(d)
            for a, cs, blk, nx in s.chain(d, 'dir ' + (path or '/')):
                if cs == 0: continue
                b = s.rb(blk, b'DB', 'dir ' + (path or '/'))
                if not b: continue
                if u32(b, 12) != d: s.err('dir', path, 'block', blk, 'names anode %x, expected %x' % (u32(b, 12), d))
                if u32(b, 16) != parent: s.err('dir', path, 'block', blk, 'names parent %x, expected %x' % (u32(b, 16), parent))
                o = 20
                while o < s.rbs and b[o]:
                    L, t = b[o], struct.unpack_from('b', b, o + 1)[0]
                    if L & 1 or o + L > s.rbs or L < 18 + b[o + 17]: s.err('dir', path, 'block', blk, 'bad entry at', o); break
                    nm = b[o + 18:o + 18 + b[o + 17]].decode('latin-1')
                    e = dict(path=path + '/' + nm, anode=u32(b, o + 2), type=t, size=u32(b, o + 6), blk=blk, off=o, date=struct.unpack_from('>HHH', b, o + 10), dir=d)
                    s.entries.append(e)
                    if s.opt & 4:               # hard links: nodes that are anodes, not data
                        p, x = o + L - 2, []
                        fl = u16(b, p)
                        for bit in (1, 2):
                            if fl & bit: p -= 2; x.append(u16(b, p))
                            else: x.append(0)
                        s.links.append(x[0] << 16 | x[1])
                    if t == 2: todo.append((e['anode'], e['path'], d))
                    o += L
        s.dirs = len(done)
        for e in s.entries:
            if e['type'] not in (-3, -16): continue
            c = s.chain(e['anode'], 'file ' + e['path']); tot = 0
            for a, cs, blk, nx in c:
                if cs == 0: continue
                if blk < s.bs or blk + cs > s.disksize: s.err('file', e['path'], 'anode %x data out of range' % a, blk, cs); continue
                tot += cs
                for k in range(blk, blk + cs):
                    if k in s.data: s.err('sector', k, 'in', e['path'], 'and', s.data[k]); break
                    s.data[k] = e['path']
            e['runs'] = c
            if tot * 512 < e['size'] and e['type'] == -3: s.err('file', e['path'], 'size', e['size'], 'but only', tot, 'sectors')
        s.deldir = []
        if s.rext:
            for i in range(min(32, u16(s.rext, 54))):
                p = u32(s.rext, 144 + 4 * i)
                if not p: continue
                b = s.rb(p, b'DD', 'deldir %d' % i)
                if b: s.deldir += [(u32(b, 32 + 32 * k), b[47 + 32 * k:47 + 32 * k + min(15, b[46 + 32 * k])].decode('latin-1')) for k in range(31) if u32(b, 32 + 32 * k)]
    def compare(s):
        s.lost, s.usedfree = [], []
        for k in range(s.bs, s.disksize):
            f = s.isfree(k)
            if k in s.data:
                if f: s.usedfree.append(k)
            elif not f: s.lost.append(k)
        if s.usedfree: s.err(len(s.usedfree), 'file sectors are marked FREE', runs(s.usedfree)[:6], Counter(s.data[k] for k in s.usedfree).most_common(8))
        if s.lost: s.err(len(s.lost), 'used sectors belong to nothing', runs(s.lost)[:40])
        fr = sum(bin(x).count('1') for x in s.bits[:(s.disksize - s.bs) // 8]) + sum(s.isfree(k) for k in range(s.bs + (s.disksize - s.bs) // 8 * 8, s.disksize))
        if fr != s.free: s.err('rootblock blocksfree', s.free, 'bitmap says', fr)
        n = (s.lastres - s.firstres + 1) // s.rc; rf = 0; s.reslost = []
        for i in range(n):
            nr = s.firstres + i * s.rc
            f = bool(s.root[512 + 12 + i // 8] & (0x80 >> (i & 7))); rf += f
            own = nr in s.res or nr < 2 + s.rbc
            if own and f: s.err('reserved block', nr, 'in use by', s.res.get(nr, 'rootblock'), 'but marked FREE')
            if not own and not f: s.reslost.append((nr, s.sec(nr, 1)[:2]))
        if s.reslost: s.err(len(s.reslost), 'used reserved blocks belong to nothing', s.reslost[:30])
        if rf != s.resfree: s.err('rootblock reserved_free', s.resfree, 'bitmap says', rf)
        for a, nm in s.deldir:                      # deleted files keep their anodes
            g = 0
            while a and g < 100000:
                n = s.anode(a)
                if not n or not n[1]: break
                if a in s.anode_owner and not s.anode_owner[a][0].startswith('deleted'): s.deldir_live.append((a, nm)); break
                s.anode_owner[a].append('deleted ' + nm); a = n[2]; g += 1
        for a in s.links:
            g = 0
            while a and g < 10000 and s.anode(a): s.anode_owner[a].append('link'); a = s.anode(a)[2]; g += 1
        s.unowned = {}
        for q, (blk, b) in s.ab.items():
            for o in range(s.apb):
                a = (q << 16 | o) if s.opt & 2 else q * s.apb + o
                n = struct.unpack_from('>III', b, 16 + 12 * o)
                if a > ROOT and n[1] and a not in s.anode_owner: s.unowned[a] = n
        if s.unowned: s.err(len(s.unowned), 'anodes in use belong to nothing:', [('%x' % a,) + n for a, n in list(s.unowned.items())[:40]])
def runs(l):
    out = []
    for k in l:
        if out and out[-1][0] + out[-1][1] == k: out[-1][1] += 1
        else: out.append([k, 1])
    return [tuple(x) for x in out]
def partitions(d):
    for i in range(16):
        if d[i * 512:i * 512 + 4] == b'RDSK': break
    p = u32(d, i * 512 + 28)
    while p != 0xffffffff:
        b = d[p * 512:p * 512 + 256]; e = struct.unpack_from('>17I', b, 128)
        cyl = e[3] * e[5]
        yield b[37:37 + b[36]].decode('latin-1'), e[9] * cyl, (e[10] - e[9] + 1) * cyl
        p = u32(b, 16)
def check(path, idx=0):
    d = open(path, 'rb').read(); nm, st, n = list(partitions(d))[idx]
    s = Pfs(d, st, n); s.part = nm; s.load(); s.walk(); s.compare(); return s
if __name__ == '__main__':
    s = check(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 0)
    print('%s: "%s" options %x stamp %d, reserved %d..%d (%d-byte blocks, %d free), data %d..%d, %d free' % (s.part, s.name, s.opt, s.stamp, s.firstres, s.lastres, s.rbs, s.resfree, s.bs, s.disksize, s.free))
    print('%d directories, %d entries, deldir %s' % (s.dirs, len(s.entries), [('%x' % a, n) for a, n in s.deldir]))
    for e in s.errs: print('ERR', e)
    print('consistent' if not s.errs else '%d problems' % len(s.errs)); sys.exit(bool(s.errs))
