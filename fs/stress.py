#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""stress.py FSW SIZE-MIB OPS SEED CUTS MKFS...: random operations through FSW on a new f2fs and on a plain folder. fsck finds nothing
wrong, and Linux sees the same tree. Then the same operations with CUTS power cuts: after each the volume is without errors, and
its tree is that after some operation (what was reported as done has to be there)."""
import os, random, shutil, subprocess as sp, sys
fsw, size, nops, seed, cuts, mkfs = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), sys.argv[6:]
R = random.Random(seed); part = 's.part'; blob = os.urandom(3 << 20); open('blob', 'wb').write(blob)
def tree(top):
    t = {}
    for d, ds, fs in os.walk(top):
        r = os.path.relpath(d, top)
        for x in ds:
            if x != 'lost+found': t[os.path.normpath(r + '/' + x)] = None
        for x in fs: t[os.path.normpath(r + '/' + x)] = hash(open(d + '/' + x, 'rb').read())
    return t
def fresh():
    open(part, 'wb').truncate(size << 20); sp.run(mkfs + [part], check=True, stdout=sp.DEVNULL, stderr=sp.DEVNULL)
ext = 'ext' in mkfs[0]
def fsck(what):
    if ext:
        # After a power cut the journal is replayed first, as at the next mount.
        if what != 'end': sp.run(['e2fsck', '-p', '-E', 'journal_only', part], capture_output=True)
        r = sp.run(['e2fsck', '-fn', part], capture_output=True, text=True); o = r.stdout + r.stderr
        if r.returncode: open('bad.log', 'w').write(o); shutil.copy(part, 'bad.part'); sys.exit(what + ': fsck: ' + o[:900])
        return
    r = sp.run(['fsck.f2fs', '--dry-run', part], capture_output=True, text=True); o = r.stdout + r.stderr
    if r.returncode or '[Fail' in o or 'ASSERT' in o: open('bad.log', 'w').write(o); shutil.copy(part, 'bad.part'); sys.exit(what + ': fsck: ' + '\n'.join(l for l in o.split('\n') if 'Fail' in l or 'ASSERT' in l)[:600])
def seen(ro=True):
    os.makedirs('sm', exist_ok=True); sp.run(['mount', '-o', 'loop' + (',ro' if ro else ''), part, 'sm'], check=True)
    try: return tree('sm')
    finally: sp.run(['umount', 'sm'], check=True)
shutil.rmtree('model', ignore_errors=True); os.mkdir('model')
dirs, files, ops, states, n = [''], [], [], [tree('model')], 0
for _ in range(nops):
    k = R.random(); n += 1; name = '/n%d%s' % (n, R.choice(['', '-a longer name than eight'.replace(' ', '_'), '-深い', '-' + 'x' * R.randrange(200)]))
    if k < .08 and len(dirs) < 30: d = R.choice(dirs) + name; dirs.append(d); os.mkdir('model' + d); ops.append('mkdir ' + d)
    elif k < .38 or not files: f = R.choice(dirs) + name; files.append(f); open('model' + f, 'wb').close(); ops.append('create ' + f)
    elif k < .68:
        f = R.choice(files); at = R.choice([0, R.randrange(9000), os.path.getsize('model' + f), R.randrange(6 << 20)]); ln = R.choice([R.randrange(1, 3000), R.randrange(1, 60000), R.randrange(1, len(blob))])
        open('piece%d' % n, 'wb').write(blob[-ln:]); h = open('model' + f, 'r+b'); h.seek(at); h.write(blob[-ln:]); h.close(); ops.append('put %s piece%d %d' % (f, n, at))
    elif k < .8:
        f = R.choice(files); d = R.choice(dirs) + name if R.random() < .7 or len(files) < 2 else R.choice([x for x in files if x != f])
        os.replace('model' + f, 'model' + d); files.remove(f); d in files or files.append(d); ops.append('mv %s %s' % (f, d))
    elif k < .9: f = R.choice(files); files.remove(f); os.remove('model' + f); ops.append('rm ' + f)
    else: f = R.choice(files); s = R.choice([0, R.randrange(1 << 13), R.randrange(4 << 20)]); os.truncate('model' + f, s); ops.append('truncate %s %d' % (f, s))
    states.append(tree('model'))
def run(cut=0):
    return sp.run([fsw, part], input='\n'.join(ops) + '\n', capture_output=True, text=True, env=dict(os.environ, CUT=str(cut)))
fresh(); r = run()
if r.returncode: open('bad.ops', 'w').write('\n'.join(ops)); sys.exit('run: ' + ' | '.join(l for l in r.stdout.split('\n') if l != 'done')[:500] + r.stderr[-3000:])
fsck('end'); t = seen()
# The quota files are wrong by design, and marked so. After the fsck of the next boot they are right.
if not ext: shutil.copy(part, 'q.part'); sp.run(['fsck.f2fs', '-a', 'q.part'], capture_output=True); q = sp.run(['fsck.f2fs', '--dry-run', 'q.part'], capture_output=True, text=True).stdout
if not ext and ('Fixing Quota' in q or 'quota_need_fsck' in q or '[Fail' in q): sys.exit('quota not repaired: ' + q[-1500:])
if t != states[-1]: sys.exit('different: ' + str([(k, k in t, k in states[-1]) for k in set(t) | set(states[-1]) if t.get(k, 0) != states[-1].get(k, 0)][:5]))
writes = int(r.stdout.split('writes ')[1].split()[0]); print('%d operations, %d blocks written, %s' % (nops, writes, r.stdout.strip().split('\n')[-1]))
calls = sp.run([fsw, part], input='', capture_output=True, text=True)
for c in range(cuts):
    cut = R.randrange(1, writes); fresh(); r = run(cut)
    if r.returncode != 9: continue
    done = r.stdout.count('done\n'); fsck('cut %d' % cut); t = seen(False)
    # A put is several transactions, one for each MiB: then the file may be between two states.
    ok = any(t == states[i] for i in (done, done + 1) if i < len(states)) or (ops[done].startswith('put') and {k: v for k, v in t.items() if k != ops[done].split()[1][1:]} == {k: v for k, v in states[done].items() if k != ops[done].split()[1][1:]})
    if not ok: sys.exit('cut %d after %d: another tree (%s)' % (cut, done, ops[done]))
print('%d power cuts ok' % cuts)
