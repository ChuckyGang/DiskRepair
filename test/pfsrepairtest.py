#!/usr/bin/env python3
"""PFS3 in-place repair test (Linux host).

The volumes are made by the REAL handler (pfs3aio through amifuse), over
many updates, so that the disk holds older copies of its blocks the way a
used disk does.  Then blocks are destroyed and host/diskrepair repairs a
copy.  The judges are test/pfsimg.py (independent reader) and the handler.

After every repair one of two things must be true:
  - the image was not changed at all, or
  - the volume is consistent, every file has the contents that were written,
    except files the repair said it cut (those hold a correct beginning) or
    found by size (reported, to be checked), and UNDO restores the damaged
    image bit for bit.

Usage: pfsrepairtest.py [--seeds N] [--fuzz N]   needs: see fstest.py"""
import hashlib, os, random, re, shutil, struct, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
import fstest
from fstest import tool, bridge, content, md5f
from pfsimg import Pfs, partitions, u32

def opt(n, d): return int(sys.argv[sys.argv.index(n) + 1]) if n in sys.argv else d

def load(img):
    d = open(img, 'rb').read(); _, st, n = list(partitions(d))[0]
    p = Pfs(d, st, n); p.load(); p.walk(); p.compare(); return p

def data_of(p, e):
    b = b''.join(p.sec(blk, cs) for a, cs, blk, nx in e.get('runs', []) if cs)
    return b[:e['size']]

def age(work, img, driver, files, rng):
    """more life for the volume: one mount per round, as with real use"""
    for r in range(7):
        ops = []
        for _ in range(rng.randint(3, 14)):
            k = rng.random()
            if k < .35 and len(files) > 20:
                p = rng.choice(sorted(files)); ops.append(['delete', p]); del files[p]
            else:
                p = rng.choice(sorted(files)) if k < .55 else '%snew_%d_%d' % (rng.choice(['', 'Docs/', 'Many/']), r, rng.randrange(10**6))
                size = rng.choice([0, rng.randint(1, 1500), rng.randint(1, 1500), rng.randint(2000, 90000)])
                seed = '%s:%d:%d' % (p, size, r)
                ops.append(['write', p, size, seed]); files[p] = content(size, seed)
            if rng.random() < .3: ops.append(['flush'])
        bridge(work, img, driver, ops + [['flush']])

def damage(buf, p, kind, rng):
    def put(nr, b): o = (p.start + nr) * 512; buf[o:o + len(b)] = b
    junk = bytes(rng.getrandbits(8) for _ in range(p.rbs))
    if kind.startswith('ab_'):
        seqs = sorted(p.ab)
        for q in ([seqs[-1]] if kind != 'ab_any' else rng.sample(seqs, min(len(seqs), rng.randint(1, 3)))):
            put(p.ab[q][0], p.sec(p.ext, p.rc) if kind == 'ab_ext' else bytes(p.rbs) if kind == 'ab_zero' else junk)
    elif kind == 'bitmap':                               # free bits of used blocks, used bits of free ones
        nr = next(n for n, o in p.res.items() if o[0].startswith('bitmap') and 'index' not in o[0])
        o = (p.start + nr) * 512 + 12
        for _ in range(40): buf[o + rng.randrange(600)] ^= 1 << rng.randrange(8)
    elif kind == 'resbitmap':
        o = (p.start + 2) * 512 + 512 + 12
        for _ in range(10): buf[o + rng.randrange((p.lastres - 1) // p.rc // 8)] ^= 1 << rng.randrange(8)
    elif kind == 'freecount':
        o = (p.start + 2) * 512; buf[o + 60:o + 64] = struct.pack('>I', 7); buf[o + 68:o + 72] = struct.pack('>I', 9)
    elif kind == 'fuzz':
        for _ in range(rng.randint(1, 3)):
            nr = rng.choice(sorted(p.res) + [2])
            if rng.random() < .5: put(nr, junk)
            else:
                for _ in range(rng.randint(1, 10)): buf[(p.start + nr) * 512 + rng.randrange(p.rbs)] = rng.getrandbits(8)

stats = {}
def one(name, kind, work, img, driver, files, rng, handler):
    p = load(img); buf = bytearray(p.d); damage(buf, p, kind, rng)
    dm = os.path.join(work, 'dm.hdf'); open(dm, 'wb').write(buf)
    fx = os.path.join(work, 'fx.hdf'); shutil.copy(dm, fx); undo = os.path.join(work, 'undo')
    if os.path.exists(undo): os.remove(undo)
    bad = []
    chk = tool('IMAGE=' + fx); dry = tool('IMAGE=' + fx, 'DRYRUN')
    if md5f(fx) != md5f(dm): bad.append('check or dry run wrote to the image')
    r = tool('IMAGE=' + fx, 'REPAIR', 'FORCE', 'ALL', 'UNDOFILE=' + undo)
    for x in (chk, dry, r):
        if x.returncode not in (0, 5, 10, 20): bad.append('exit code %d' % x.returncode)
    cut = re.findall(r"Cut '(.*)' to (\d+) of", r.stdout); found = re.findall(r"'(.*)': contents found again", r.stdout)
    if r.returncode != 0:
        out = 'refused'
        if md5f(fx) != md5f(dm): bad.append('refused, but the image changed')
    else:
        out = 'repaired'
        if md5f(fx) != md5f(dm):
            q = load(fx)
            errs = [e for e in q.errs if not (cut and 'used sectors belong to nothing' in e)
                    and not (kind == 'fuzz' and 'anodes in use belong to nothing' in e)]   # from a destroyed deldir entry: harmless
            if errs: bad.append('not consistent: %s' % errs[:4])
            if q.deldir_live: bad.append('deldir names live anodes')
            got = {e['path'][1:]: e for e in q.entries if e['type'] == -3}
            if kind == 'fuzz':
                # PFS3 has no checksums: a changed letter in a name or a changed
                # size is just another name or size.  Not the repair's doing if
                # the damaged image says the same about the same blocks.
                try: was = {e['path'][1:]: (e['size'], e.get('runs')) for e in load(dm).entries}
                except Exception: was = {}
                files = dict(files); first = {e['anode']: e['path'][1:] for e in p.entries}
                for f, e in got.items():
                    o = first.get(e['anode'])
                    if f not in files and o in files and o not in got: files[f] = files.pop(o)
                    if was.get(f) == (e['size'], e.get('runs')) and (f not in files or len(files[f]) != e['size']): files[f] = data_of(q, e)
                for f in list(files):
                    if f not in got and f not in was: del files[f]
            if set(got) != set(files): bad.append('files missing %s extra %s' % (sorted(set(files) - set(got))[:4], sorted(set(got) - set(files))[:4]))
            for f, e in got.items():
                want, have, b = files.get(f, b''), data_of(q, e), os.path.basename(f)
                if have == want: continue
                if any(c[0] == b for c in cut) and want.startswith(have): continue
                bad.append('%s: wrong contents%s' % (f, ' (reported as found by size)' if b in found else ''))
            if tool('IMAGE=' + fx).returncode not in ((0, 5) if cut else (0,)): bad.append('check after the repair is not clean')
            if handler:                                  # the real judge, and it goes on using the volume
                h = os.path.join(work, 'h.hdf'); shutil.copy(fx, h)
                keep = dict(files)
                vict = sorted(f for f in files if not any(c[0] == os.path.basename(f) for c in cut))[:3]
                ops = [['delete', v] for v in vict] + [['write', 'after_%d' % i, 3000 * i, 'after%d' % i] for i in range(12)]
                bridge(work, h, driver, ops + [['flush']])
                for v in vict: del keep[v]
                for i in range(12): keep['after_%d' % i] = content(3000 * i, 'after%d' % i)
                q = load(h); errs = [e for e in q.errs if not (cut and 'used sectors belong to nothing' in e)]
                if errs: bad.append('after use by the handler: %s' % errs[:4])
                for e in q.entries:
                    f = e['path'][1:]
                    if e['type'] == -3 and data_of(q, e) != keep.get(f) and not any(c[0] == e['path'].split('/')[-1] for c in cut):
                        bad.append('after use by the handler: %s wrong' % f)
            tool('IMAGE=' + fx, 'UNDO', 'FORCE', 'UNDOFILE=' + undo)
            if md5f(fx) != md5f(dm): bad.append('undo is not exact')
        elif kind not in ('fuzz', 'clean'): bad.append('damage not noticed')
    if out == 'refused' and kind in ('bitmap', 'resbitmap', 'freecount', 'clean'): bad.append('refused:\n' + r.stdout[-500:])
    if kind == 'clean' and (chk.returncode or md5f(fx) != md5f(dm)): bad.append('a healthy volume is not left alone: ' + chk.stdout)
    s = stats.setdefault(kind, dict(repaired=0, refused=0, cut=0, found=0, FAILED=0))
    s[out] += 1; s['cut'] += len(cut); s['found'] += len(found); s['FAILED'] += bool(bad)
    if bad:
        keepf = os.path.join(work, 'fail_%s.hdf' % name); shutil.copy(dm, keepf)
        print('FAIL', name, keepf); [print('    ', b[:700]) for b in bad[:5]]

def main():
    driver = fstest.KINDS['pfs3'][1]
    for need in (fstest.AMIPART, fstest.PYTHON, driver):
        if not need or not os.path.exists(need): print('SKIP: %s not found' % need); return 0
    for seed in range(opt('--seeds', 4)):
        rng = random.Random('pfsrepair%d' % seed)
        work = tempfile.mkdtemp(prefix='pfsrep_', dir=os.environ.get('FSTEST_WORK'))
        img, driver, files0 = fstest.build(work, 'pfs3', rng)
        p = load(img); files = {e['path'][1:]: data_of(p, e) for e in p.entries if e['type'] == -3}
        assert {k: hashlib.md5(v).hexdigest() for k, v in files.items()} == files0
        age(work, img, driver, files, rng)
        p = load(img)
        assert not p.errs, p.errs
        for kind in ('clean', 'ab_ext', 'ab_zero', 'ab_junk', 'ab_any', 'ab_any', 'bitmap', 'resbitmap', 'freecount'):
            one('%d_%s' % (seed, kind), kind, work, img, driver, files, rng, True)
        for i in range(opt('--fuzz', 40)): one('%d_fuzz%d' % (seed, i), 'fuzz', work, img, driver, files, rng, False)
    for k, s in stats.items(): print('%-10s %s' % (k, '  '.join('%s %d' % x for x in s.items())))
    n = sum(s['FAILED'] for s in stats.values()); print('%d failure(s)' % n); return bool(n)
if __name__ == '__main__': sys.exit(main())
