# SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
# card-delta.py <old root mount> <new root mount> <out dir>   (runs as root in the build VM)
# What must change on the card: every file, link or directory of the new root that differs from the old one, copied
# into <out>/files with a list of what to do with each. Nothing is listed for removal, and the account's own files are
# left alone.
import filecmp, json, os, shutil, stat, sys
old, new, out = sys.argv[1:4]
KEEP = ('/Users', '/private/var', '/var', '/private/etc/passwd', '/private/etc/master.passwd', '/private/etc/group',
        '/etc/passwd', '/etc/master.passwd', '/etc/group', '/lost+found')
shutil.rmtree(out, ignore_errors=True)
os.makedirs(out + '/files')
todo, gone = [], 0

def kept(p):
    return any(p == k or p.startswith(k + '/') for k in KEEP)

for root, dirs, files in os.walk(new):
    for name in sorted(dirs) + sorted(files):
        n = os.path.join(root, name)
        p = n[len(new):]
        o = old + p
        if kept(p):
            continue
        s = os.lstat(n)
        t = os.lstat(o) if os.path.lexists(o) else None
        meta = dict(path=p, mode=s.st_mode, uid=s.st_uid, gid=s.st_gid)
        same_kind = t is not None and stat.S_IFMT(t.st_mode) == stat.S_IFMT(s.st_mode)
        same_meta = same_kind and (t.st_mode, t.st_uid, t.st_gid) == (s.st_mode, s.st_uid, s.st_gid)
        if stat.S_ISLNK(s.st_mode):
            if same_kind and os.readlink(o) == os.readlink(n):
                continue
            todo.append(dict(meta, kind='link', target=os.readlink(n), existed=t is not None))
        elif stat.S_ISDIR(s.st_mode):
            if same_meta:
                continue
            todo.append(dict(meta, kind='dir', existed=same_kind))
        elif stat.S_ISREG(s.st_mode):
            if same_meta and filecmp.cmp(o, n, shallow=False):
                continue
            src = '%d' % len(todo)
            shutil.copyfile(n, out + '/files/' + src)
            todo.append(dict(meta, kind='file', src=src, size=s.st_size, existed=t is not None))
for root, dirs, files in os.walk(old):
    gone += sum(not os.path.lexists(new + os.path.join(root, f)[len(old):]) for f in files
                if not kept(os.path.join(root, f)[len(old):]))
# media for the player, not part of either image: <source> <path on the card> pairs after the three directories
for src, p in zip(sys.argv[4::2], sys.argv[5::2]):
    parent = os.path.dirname(p)
    if not os.path.isdir(old + parent) and not any(e['path'] == parent for e in todo):
        todo.append(dict(path=parent, mode=0o41777, uid=0, gid=0, kind='dir', existed=False))
    name = '%d' % len(todo)
    shutil.copyfile(src, out + '/files/' + name)
    todo.append(dict(path=p, mode=0o100644, uid=0, gid=0, kind='file', src=name, size=os.path.getsize(src),
                     existed=os.path.lexists(old + p)))
json.dump(todo, open(out + '/todo.json', 'w'), indent=1)
print(len(todo), 'entries,', sum(e.get('size', 0) for e in todo) // (1 << 20), 'MB;', gone, 'files only in the old root')
