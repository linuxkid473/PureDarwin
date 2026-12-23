# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# apply-delta.py <ext4 device or image> <delta dir> <backup dir>
# Writes the entries of <delta dir>/todo.json into an unmounted ext4 filesystem with debugfs, saving each file it
# replaces to <backup dir> first, then reads every written file back and compares it.
import filecmp, json, os, subprocess, sys, tempfile

DEBUGFS = os.environ.get('DEBUGFS', '/opt/homebrew/opt/e2fsprogs/sbin/debugfs')
dev, delta, backup = sys.argv[1:4]
todo = json.load(open(delta + '/todo.json'))
os.makedirs(backup, exist_ok=True)


def q(s):
    assert '"' not in s and '\n' not in s, s
    return '"%s"' % s


def debugfs(cmds, write=False):
    with tempfile.NamedTemporaryFile('w', suffix='.debugfs') as f:
        f.write('\n'.join(cmds) + '\n')
        f.flush()
        r = subprocess.run([DEBUGFS] + (['-w'] if write else []) + ['-f', f.name, dev], capture_output=True, text=True)
    if r.returncode:
        sys.exit('debugfs failed: ' + r.stderr[-2000:])
    return r.stdout + r.stderr


# what is there now, kept so that it can be put back. A second run keeps the first run's copies
old = [(i, e) for i, e in enumerate(todo) if e['kind'] == 'file' and e['existed']]
dumps = ['dump %s %s' % (q(e['path']), q(os.path.join(backup, str(i)))) for i, e in old
         if not os.path.exists(os.path.join(backup, str(i)))]
if dumps:
    print('saving %d files being replaced...' % len(dumps))
    debugfs(dumps)

cmds = []
for e in todo:
    parent, name = os.path.split(e['path'])
    if e['kind'] == 'dir':
        if not e['existed']:
            cmds += ['cd %s' % q(parent), 'mkdir %s' % q(name)]
    else:
        cmds += ['cd %s' % q(parent), 'rm %s' % q(name)]  # "not found" is fine
        if e['kind'] == 'link':
            cmds.append('symlink %s %s' % (q(name), q(e['target'])))
        else:
            cmds.append('write %s %s' % (q(os.path.join(delta, 'files', e['src'])), q(name)))
    cmds.append('cd /')
    for field, value in (('mode', '0%o' % e['mode']), ('uid', e['uid']), ('gid', e['gid'])):
        cmds.append('set_inode_field %s %s %s' % (q(e['path']), field, value))
print('writing %d entries, %d MB...' % (len(todo), sum(e.get('size', 0) for e in todo) >> 20))
log = debugfs(cmds, write=True)

bad = 0
with tempfile.TemporaryDirectory() as tmp:
    files = [(i, e) for i, e in enumerate(todo) if e['kind'] == 'file']
    debugfs(['dump %s %s' % (q(e['path']), q(os.path.join(tmp, str(i)))) for i, e in files])
    for i, e in files:
        got = os.path.join(tmp, str(i))
        if not os.path.exists(got) or not filecmp.cmp(got, os.path.join(delta, 'files', e['src']), shallow=False):
            print('WRONG on the card:', e['path'])
            bad += 1
if bad:
    open(backup + '/debugfs.log', 'w').write(log)
    sys.exit('%d files did not come out right, see %s/debugfs.log' % (bad, backup))
print('verified %d files' % len(files))
