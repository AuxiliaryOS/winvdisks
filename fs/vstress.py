#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""vstress.py [--no-journal] VTEST f2fs|ext4 SIZE-MIB OPS SEED CUTS MKFS...: random operations through wvd_volume.h. The volume was
full of other data before. fsck finds nothing wrong, Linux sees the same files, and all of them are zeros with blocks. The same after
power cuts.

--no-journal (ext4): the volume is made without one. After a power cut, what only takes room passes for e2fsck to tidy up: inodes and
blocks taken that nothing uses, new things without a name, and counts that are too high. A name that moves may be there twice."""
import os, random, re, shutil, subprocess as sp, sys
plain = '--no-journal' in sys.argv
if plain: sys.argv.remove('--no-journal')
test, fs, size, nops, seed, cuts, mkfs = os.path.abspath(sys.argv[1]), sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), int(sys.argv[6]), sys.argv[7:]
if plain:
    if fs != 'ext4': sys.exit('--no-journal is for ext4')
    mkfs += ['-O', '^has_journal']
R = random.Random(seed); d = 'vs.%s.%d' % (fs, seed); shutil.rmtree(d, ignore_errors=True); os.makedirs(d + '/m'); os.chdir(d)
part = 'part'
def mount(*o): sp.run(['mount', '-t', fs, '-o', ','.join(('loop',) + o), part, 'm'], check=True)
def umount(): sp.run(['umount', 'm'], check=True)
open('base', 'wb').truncate(size << 20); part = 'base'; sp.run(mkfs + [part], check=True, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
mount()
with open('/dev/urandom', 'rb') as r, open('m/fill', 'wb') as w:
    try:
        while True: w.write(r.read(1 << 20))
    except OSError: pass
def settle(): sp.run(['sync', '-f', 'm'], check=True)      # this volume only: others on the machine are not ours to wait for
settle(); keep = os.urandom(5 << 20); os.remove('m/fill'); settle(); open('m/keep', 'wb').write(keep); os.mkdir('m/top'); umount(); part = 'part'
def fresh(): sp.run(['cp', '--sparse=always', 'base', part], check=True)
# What e2fsck may say about a volume without a journal after a power cut.
LEFT = [r'^$', r'^e2fsck \d', r'^Pass \d', r'^Fix\? no', r'^Clear\? no', r'^Connect to /lost\+found\? no',
        r'^Unconnected directory inode', r"^'\.\.' in .* should be <The NULL inode>", r'^Unattached (zero-length )?inode',
        r'is a zero-length directory', r'^Inode bitmap differences:( +[+-]\d+)+$', r'^Block bitmap differences: ( -\S+)+$',
        r'count wrong', r'bitmap does not match checksum', r'^IGNORED', r'WARNING: Filesystem still has errors',
        r'^part: \d+/\d+ files', r'^Deleted inode \d+ has zero dtime']
def over(line):
    m = re.match(r'Inode \d+ ref count is (\d+), should be (\d+)', line)
    return bool(m) and int(m[1]) > int(m[2])
def serious(o):
    # An inode that is half made, or taken and marked free, is acceptable only if no name leads to it.
    nums = set(re.findall(r'^Inode (\d+) is a zero-length', o, re.M)) | set(re.findall(r'^Deleted inode (\d+) has zero dtime', o, re.M))
    for l in re.findall(r'^Inode bitmap differences:(.*)$', o, re.M): nums |= set(re.findall(r'\+(\d+)', l))
    named = []
    for n in sorted(nums):
        out = sp.run(['debugfs', '-R', 'ncheck %s' % n, part], capture_output=True, text=True).stdout
        if re.search(r'^%s\s+\S' % n, out, re.M): named.append('inode %s has a name' % n)
    return named + [l for l in o.split('\n') if not over(l) and not any(re.search(p, l) for p in LEFT)]
def fsck(what):
    if fs == 'ext4':
        if what != 'end': sp.run(['e2fsck', '-p', '-E', 'journal_only', part], capture_output=True)
        r = sp.run(['e2fsck', '-fn', part], capture_output=True, text=True); o = r.stdout + r.stderr; bad = r.returncode
        if plain and what != 'end' and bad:
            bad = serious(o); o = '\n'.join(bad)
    else:
        r = sp.run(['fsck.f2fs', '--dry-run', part], capture_output=True, text=True); o = r.stdout + r.stderr; bad = r.returncode or '[Fail' in o or 'ASSERT' in o
    if bad: sys.exit('%s: fsck: %s' % (what, '\n'.join(l for l in o.split('\n') if fs == 'ext4' or 'Fail' in l or 'ASSERT' in l)[:900]))
def seen(what):
    t = {}; mount()
    try:
        if open('m/keep', 'rb').read() != keep: sys.exit(what + ': another file changed')
        for at, ds, fl in os.walk('m'):
            rel = os.path.relpath(at, 'm')
            for x in ds: t[os.path.normpath(rel + '/' + x)] = None
            for x in fl:
                p = at + '/' + x; s = os.stat(p); n = os.path.normpath(rel + '/' + x); t[n] = s.st_size
                if n == 'keep': continue
                with open(p, 'rb') as h:
                    while b := h.read(1 << 20):
                        if b.count(0) != len(b): sys.exit('%s: %s is not zeros' % (what, n))
                if s.st_blocks * 512 < s.st_size: sys.exit('%s: %s has holes' % (what, n))
    finally: umount()
    t.pop('lost+found', None); return t
model = {'keep': len(keep), 'top': None}; ops, states = [], [dict(model)]
for n in range(nops):
    k = R.random(); dirs = [''] + [x for x in model if model[x] is None]; files = [x for x in model if model[x] is not None and x != 'keep']
    where = R.choice(dirs); name = (where + '/' if where else '') + 'n%d%s' % (n, R.choice(['', '-深い', '-' + 'x' * R.randrange(200)]))
    if k < .1: ops.append('mkdir ' + name); model[name] = None
    elif k < .35 or not files: ops.append('create ' + name); model[name] = 0
    elif k < .76:
        f = R.choice(files); total = sum(v or 0 for v in model.values())
        add = R.choice([R.randrange(1, 9000), 4096 * R.randrange(1, 600), R.randrange(1, 40 << 20)])
        if total + add > (size << 20) * .55: continue
        model[f] += add; ops.append('grow %s %d' % (f, model[f]))
    elif k < .84: f = R.choice(files); model[f] = R.choice([0, R.randrange(model[f] + 1), model[f] // 4096 * 4096]); ops.append('shrink %s %d' % (f, model[f]))
    elif k < .9: f = R.choice(files); model[name] = model.pop(f); ops.append('mv %s %s' % (f, name))
    else: f = R.choice(files); del model[f]; ops.append('rm ' + f)
    states.append(dict(model))
    if R.random() < .1: ops.append('reopen'); states.append(dict(model))
def run(cut=0): return sp.run([test, part, fs], input='\n'.join(ops) + '\n', capture_output=True, text=True, env=dict(os.environ, CUT=str(cut)))
fresh(); r = run()
if r.returncode: sys.exit('run: ' + ' | '.join('%s: %s' % x for x in zip(ops, r.stdout.split('\n')) if x[1] != 'done 0')[:600] + r.stdout[-200:] + r.stderr[-3000:])
fsck('end'); t = seen('end')
if t != states[-1]: sys.exit('different: ' + str([(k, t.get(k), states[-1].get(k)) for k in set(t) | set(states[-1]) if t.get(k, 0) != states[-1].get(k, 0)][:5]))
last = r.stdout.strip().split('\n')[-1]; writes = int(last.split('writes ')[1].split()[0]); hit = 0
for c in range(cuts):
    cut = R.randrange(1, writes); fresh(); r = run(cut)
    if r.returncode != 9: continue
    hit += 1; done = r.stdout.count('done 0\n'); fsck('cut %d' % cut); t = seen('cut %d' % cut)
    a = states[done]; b = states[min(done + 1, len(states) - 1)]
    # Growing goes in steps of up to 128 MiB: then the size may be between the two.
    ok = t in (a, b) or (ops[done].split()[0] in ('grow', 'shrink') and set(t) == set(a) and all(a[k] == t[k] or min(a[k], b[k]) <= t[k] <= max(a[k], b[k]) for k in t))
    # Without a journal a rename is not one step: the new name is there before the old one goes.
    ok = ok or (plain and ops[done].split()[0] == 'mv' and set(t) == set(a) | set(b) and all(t[k] == a.get(k, b.get(k)) for k in t))
    if not ok: sys.exit('cut %d after %d: another tree (%s): %s' % (cut, done, ops[done], [(k, t.get(k), a.get(k)) for k in set(t) | set(a) if t.get(k, 0) != a.get(k, 0)][:4]))
print('%s seed %d: %d operations, %d power cuts ok; %s' % (fs, seed, len(ops), hit, last))
