#!/usr/bin/env python3
"""The drivers for other systems' disks (ext4, NTFS, exFAT), on this computer.

Makes disks with the tools of those systems, fills them through Linux, and compares
what the kernel's drivers (build/unit/fstool: the same C files, with sanitizers) say
is on them with what Linux says. Then exFAT the other way round: our driver changes
a disk, and fsck.exfat and another driver look at the result. The same for encrypted
disks (/bin/cryptdisk's part of it, build/unit/lukstool) and cryptsetup. Then damaged
disks, on which nothing may crash or go on for ever.

It mounts images, so it needs root's rights, and uses sudo if it has none.
Needs: e2fsprogs, ntfs-3g, exfatprogs, exfat-fuse, cryptsetup-bin.

Usage: fstest.py [--only NAME] [--damage ROUNDS] [--seed SEED]
"""
import argparse, os, random, re, shutil, subprocess, sys, tempfile, time, zlib
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, '..', 'build', 'unit', 'fstool')
NAME_MOST = 63                      # bytes: VFS_NAME_MAX without its '\0'
failures = []


def run(*command, **more):
    r = subprocess.run([str(c) for c in command], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **more)
    if r.returncode != 0:
        raise RuntimeError('%s\n%s' % (' '.join(map(str, command)), r.stdout.decode('utf-8', 'replace')))
    return r.stdout.decode('utf-8', 'surrogateescape')


class Mounted:
    """An image, mounted by Linux while the block runs."""
    def __init__(self, image, how):
        self.at = image + '.mnt'
        self.how = how
        self.image = image
        self.loop = None

    def __enter__(self):
        os.makedirs(self.at, exist_ok=True)
        source = self.image
        if self.how is EXFAT:               # it takes only a block device
            source = self.loop = run('losetup', '--find', '--show', self.image).strip()
        try:
            run(*self.how, source, self.at)
        except RuntimeError:
            self.let_go()
            raise
        return self.at

    def let_go(self):
        if self.loop:
            run('losetup', '-d', self.loop)

    def __exit__(self, *_):
        for tries in range(20):
            if subprocess.run(['umount', self.at], stderr=subprocess.DEVNULL).returncode == 0:
                self.let_go()
                return
            time.sleep(0.2)
        raise RuntimeError('cannot unmount ' + self.at)


EXT = ['mount', '-o', 'loop']
EXT_READ = ['mount', '-o', 'loop,ro']
NTFS = ['ntfs-3g', '-o', 'compression,streams_interface=none']
EXFAT = ['mount.exfat-fuse']


def shown(name):
    """A name as inos shows it."""
    data = os.fsencode(name)
    if len(data) <= NAME_MOST:
        return data
    end = NAME_MOST
    while end > 0 and data[end] & 0xC0 == 0x80:
        end -= 1
    return data[:end]


def truth(top, full):
    """What Linux says is there: {path: facts}. full: with modes, owners and dates."""
    out = {}

    def visit(directory, path):
        for e in os.scandir(directory):
            mine = path + b'/' + shown(e.name)
            st = e.stat(follow_symlinks=False)
            facts = ()
            if full:
                facts = (st.st_mode & 0o7777, st.st_uid, st.st_gid, st.st_nlink, int(st.st_mtime) & 0xFFFFFFFF)
            if e.is_symlink():
                out[mine] = ('l', os.fsencode(os.readlink(e.path))) + facts
            elif e.is_dir():
                out[mine] = ('d', b'') + facts
                visit(e.path, mine)
            elif e.is_file():
                crc = 0
                with open(e.path, 'rb') as f:
                    while data := f.read(1 << 20):
                        crc = zlib.crc32(data, crc)
                out[mine] = ('f', b'%d %08x' % (st.st_size, crc)) + facts
            else:
                out[mine] = ('o', b'') + facts
    visit(top, b'')
    return out


def ours(image, full):
    r = subprocess.run([TOOL, image, 'dump'], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0:
        raise RuntimeError('fstool: %s%s' % (r.stdout[-500:].decode('latin1'), r.stderr[-3000:].decode('latin1')))
    out, notes = {}, []
    for line in r.stdout.split(b'\n'):
        words = line.split(b'\t')
        if not line.startswith(b'/') or len(words) != 8:
            if line and not line.startswith(b'usage'):
                notes.append(line.decode('utf-8', 'replace'))
            continue
        facts = (int(words[2], 8),) + tuple(int(w) for w in words[3:7]) if full else ()
        if words[0] in out:
            notes.append('twice: %r' % words[0])
        out[words[0]] = (words[1].decode(), words[7]) + facts
    return out, notes


def compare(name, image, want, full=True, expected_notes=0):
    got, notes = ours(image, full)
    wrong = []
    for path in sorted(set(want) | set(got)):
        if want.get(path) != got.get(path):
            wrong.append('%s: is %s, should be %s' % (path.decode('utf-8', 'replace'), got.get(path), want.get(path)))
    if len(notes) > expected_notes:
        wrong += notes
    r = subprocess.run([TOOL, image, 'read', '7'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        wrong.append(r.stdout.decode('utf-8', 'replace')[-3000:])
    report(name, wrong, '%d files and directories' % len(want))


def report(name, wrong, what=''):
    if wrong:
        failures.append(name)
        print('FAILED %s: %d differences' % (name, len(wrong)))
        for w in wrong[:12]:
            print('    ' + w)
    else:
        print('ok     %s%s' % (name, ': ' + what if what else ''))
    sys.stdout.flush()


def probe(image):
    return run(TOOL, image, 'probe').rstrip('\n').split('\t')


# ---- What goes on the disks -------------------------------------------------------------

def content(rng, size, kind):
    if kind == 'text':              # packs well
        words = [b'disk', b'block', b'inode', b'the ', b'of ', b'\n', b'0123456789', b'inos']
        data = b''.join(rng.choices(words, k=size // 3 + 8))
        while len(data) < size:
            data += data
        return data[:size]
    if kind == 'zeros':
        return bytes(size)
    return rng.randbytes(size)


def fill(top, rng, unix, many=2500, big=6 << 20):
    """Files of the kinds that file systems treat differently."""
    def put(path, data):
        with open(os.path.join(top, path), 'wb') as f:
            f.write(data)

    for size in (0, 1, 59, 60, 61, 100, 511, 512, 513, 700, 1023, 1024, 4095, 4096, 4097, 65535, 65536, 65537, 300001):
        put('size-%d' % size, content(rng, size, 'random'))
        put('text-%d' % size, content(rng, size, 'text'))
    put('big', content(rng, big, 'random'))
    put('big-text', content(rng, big, 'text') + bytes(200000) + content(rng, 100001, 'text'))
    for name in ('a name with spaces.txt', 'Grüße.txt', 'Здравствуй мир', '日本語のファイル', 'emoji 🎹 here', 'UPPER', 'a' * 63,
                 'b' * 64, 'c' * 200 + '.txt', 'ж' * 60, 'x' + '日' * 40, 'dots.in.the.name', '.hidden'):
        put(name, os.fsencode(name))
    deep = top
    for i in range(8):
        deep = os.path.join(deep, 'level %d' % i)
        os.mkdir(deep)
        with open(os.path.join(deep, 'here'), 'w') as f:
            f.write('level %d\n' % i)
    os.mkdir(os.path.join(top, 'many'))
    for i in range(many):
        with open(os.path.join(top, 'many', 'file number %d of the many' % i), 'w') as f:
            f.write('%d\n' % (i * i))
    for i in range(0, many, 3):     # holes among the entries
        os.remove(os.path.join(top, 'many', 'file number %d of the many' % i))
    # Two files that grow by turns, so that neither lies in one piece.
    with open(os.path.join(top, 'turn-a'), 'wb') as a, open(os.path.join(top, 'turn-b'), 'wb') as b:
        for i in range(150):
            for f in (a, b):
                f.write(content(rng, 5000, 'random'))
                f.flush()
                os.fsync(f.fileno())
    os.mkdir(os.path.join(top, 'empty'))


def fill_sparse(top, rng):
    with open(os.path.join(top, 'sparse'), 'wb') as f:
        for at in (0, 70000, 1 << 20, (1 << 20) + 300000, 40 << 20):
            f.seek(at)
            f.write(content(rng, 5001, 'random'))
        f.truncate((41 << 20) + 77)
    with open(os.path.join(top, 'only-a-hole'), 'wb') as f:
        f.truncate(3 << 20)


def fill_unix(top, rng, extents):
    os.symlink('size-100', os.path.join(top, 'short link'))
    os.symlink('/' + 'very/long/' * 30 + 'end', os.path.join(top, 'long link'))
    os.link(os.path.join(top, 'big'), os.path.join(top, 'big again'))
    os.mkfifo(os.path.join(top, 'fifo'))
    for path, mode, uid, gid, when in (('size-1', 0o4755, 0, 0, 1), ('size-59', 0o600, 1000, 1000, 1234567890),
                                       ('size-60', 0o644, 100000, 70000, 2000000000), ('empty', 0o1777, 65534, 65534, 86400)):
        os.chown(os.path.join(top, path), uid, gid)
        os.chmod(os.path.join(top, path), mode)
        os.utime(os.path.join(top, path), (when, when))
    if extents:                     # room that was never written reads as zeros
        with open(os.path.join(top, 'reserved'), 'wb') as f:
            os.posix_fallocate(f.fileno(), 0, 900000)
            f.seek(200000)
            f.write(content(rng, 10000, 'random'))
        with open(os.path.join(top, 'hundreds of pieces'), 'wb') as f:
            for i in range(900):    # more extents than the inode and one block hold
                f.seek(i * 3 * 4096)
                f.write(content(rng, 100, 'random'))


# ---- The disks ------------------------------------------------------------------------------

def blank(path, mib):
    if os.path.exists(path):
        os.remove(path)
    with open(path, 'wb') as f:
        f.truncate(mib << 20)
    return path


EXT_KINDS = {
    # name: type for us, mkfs options
    'ext2-1k':      ('ext2', ['-t', 'ext2', '-b', '1024']),
    'ext2-4k':      ('ext2', ['-t', 'ext2', '-b', '4096']),
    'ext3-2k':      ('ext3', ['-t', 'ext3', '-b', '2048']),
    'ext4':         ('ext4', ['-t', 'ext4', '-b', '4096']),
    'ext4-1k':      ('ext4', ['-t', 'ext4', '-b', '1024', '-O', '^64bit,^metadata_csum']),
    'ext4-meta-bg': ('ext4', ['-t', 'ext4', '-b', '1024', '-O', '64bit,meta_bg,^resize_inode,^flex_bg']),
    'ext4-odd':     ('ext4', ['-t', 'ext4', '-b', '4096', '-I', '128', '-O', '^has_journal,sparse_super2']),
}


def make_ext(work, name, seed):
    rng = random.Random(seed)
    kind, options = EXT_KINDS[name]
    image = blank(os.path.join(work, name + '.img'), 160)
    run('mke2fs', '-q', '-F', '-L', 'Someone Else', *options, image)
    with Mounted(image, EXT) as top:
        fill(top, rng, True)
        fill_sparse(top, rng)
        fill_unix(top, rng, kind == 'ext4')
        want = truth(top, True)
    said = probe(image)
    report(name + ': what it is', [] if said == [kind, 'Someone Else', '0'] else [str(said)])
    compare(name, image, want)
    return image


def dirty_ext(work, name, seed):
    """As after a power cut: changes that are in the journal alone, in several
    transactions, among them blocks that were metadata and then became data."""
    rng = random.Random(seed)
    image = blank(os.path.join(work, name + '-dirty.img'), 64)
    cut = image + '.cut'
    run('mke2fs', '-q', '-F', *EXT_KINDS[name][1], image)
    with Mounted(image, ['mount', '-o', 'loop,commit=1']) as top:
        for i in range(40):
            os.mkdir(os.path.join(top, 'dir %d' % i))
            for k in range(20):
                with open(os.path.join(top, 'dir %d' % i, 'file %d' % k), 'wb') as f:
                    f.write(content(rng, 3000, 'text'))
            if i % 8 == 7:
                os.sync()
            if i % 5 == 4:          # its directory blocks become free, and data
                shutil.rmtree(os.path.join(top, 'dir %d' % (i - 2)))
                with open(os.path.join(top, 'data %d' % i), 'wb') as f:
                    f.write(content(rng, 200000, 'random'))
                    f.flush()
                    os.fsync(f.fileno())
        os.sync()
        shutil.copyfile(image, cut)
    before = open(cut, 'rb').read()
    notes = [n for n in ours(cut, True)[1] if 'not cleanly' in n]
    copy = cut + '.replayed'
    shutil.copyfile(cut, copy)
    with Mounted(copy, EXT) as top:                 # Linux replays the journal
        want = truth(top, True)
    compare(name + ', not cleanly unmounted', cut, want, expected_notes=1)
    wrong = [] if notes else ['it had no journal to read: the test shows nothing']
    if open(cut, 'rb').read() != before:
        wrong.append('the disk changed')
    report(name + ': ' + (notes[0] if notes else 'journal'), wrong)
    os.remove(copy)
    os.remove(image)
    return cut


def make_ntfs(work, name, cluster, seed):
    rng = random.Random(seed)
    image = blank(os.path.join(work, name + '.img'), 200)
    run('mkntfs', '-q', '-F', '-c', cluster, '-L', 'Windows', image)
    with Mounted(image, NTFS) as top:
        packed = cluster <= 4096
        if packed:
            os.mkdir(os.path.join(top, 'packed'))
            os.setxattr(os.path.join(top, 'packed'), 'system.ntfs_attrib_be', (0x810).to_bytes(4, 'big'))
        fill(top, rng, False)
        fill_sparse(top, rng)
        if packed:
            fill(os.path.join(top, 'packed'), rng, False, many=20, big=1 << 20)
            for i in range(6):      # sizes near those of the units it packs
                for size in (cluster * 16 * (i + 1) - 1, cluster * 16 * (i + 1), cluster * 16 * (i + 1) + 1):
                    with open(os.path.join(top, 'packed', 'unit-%d' % size), 'wb') as f:
                        f.write(content(rng, size, rng.choice(['text', 'random', 'zeros'])))
            is_packed = int.from_bytes(os.getxattr(os.path.join(top, 'packed', 'big-text'), 'system.ntfs_attrib_be'), 'big')
            if not is_packed & 0x800:
                raise RuntimeError('ntfs-3g did not compress anything')
        want = truth(top, False)
    said = probe(image)
    report(name + ': what it is', [] if said[0] == 'ntfs' and said[2] == '0' else [str(said)])
    compare(name, image, want, full=False)
    return image


def make_exfat(work, name, cluster, seed):
    rng = random.Random(seed)
    image = blank(os.path.join(work, name + '.img'), 200)
    run('mkfs.exfat', '-c', cluster, '-L', 'CAMERA', image)
    with Mounted(image, EXFAT) as top:
        fill(top, rng, False, many=900)
        want = truth(top, False)
    said = probe(image)
    report(name + ': what it is', [] if said == ['exfat', 'CAMERA', '0'] else [str(said)])
    compare(name, image, want, full=False)
    change_exfat(work, name, image, want, rng)
    return image


def change_exfat(work, name, image, was, rng):
    """Our driver changes the disk; a model in memory does the same."""
    mark = image + '.changed'
    shutil.copyfile(image, mark)
    blob = os.path.join(work, name + '.blob')
    data = content(rng, 3 << 20, 'random')
    with open(blob, 'wb') as f:
        f.write(data)
    files, directories, lines, expect = {}, {''}, [], []
    names = ['f%d.txt' % i for i in range(12)] + ['Ünï %d' % i for i in range(6)] + ['%d ' % i + 'long ' * 30 + 'end' for i in range(4)]

    def do(ok, *words):
        lines.append('\t'.join(map(str, words)))
        expect.append(ok)

    def some_file():
        return rng.choice(sorted(files)) if files else None

    def taken(path):
        return path in files or path in directories

    for step in range(700):
        what = rng.random()
        path = rng.choice(sorted(directories)) + '/' + rng.choice(names)
        old = some_file()
        if what < 0.2:
            do(not taken(path), 'create', path)
            if not taken(path):
                files[path] = bytearray()
        elif what < 0.26 and len(directories) < 12:
            path = 'dir '.join(re.fullmatch('(.*/)(.*)', path).groups())     # at the start: names are cut at 63 bytes
            do(not taken(path), 'mkdir', path)
            directories.add(path)
        elif what < 0.72 and old:
            size = rng.choice([1, 100, 4096, 5000, 70000, 300000])
            size = rng.randrange(1, size + 1)
            start = rng.randrange(len(data) - size)
            to = len(files[old])
            where = rng.random()
            if where < 0.4:
                do(True, 'write', old, 'end', size, start)
            else:
                to = rng.randrange(to + 1) if where < 0.8 else to + rng.randrange(200000)
                do(True, 'write', old, to, size, start)
            if to > len(files[old]):
                files[old] += bytes(to - len(files[old]))
            files[old][to:to + size] = data[start:start + size]
        elif what < 0.78 and old:
            do(True, 'truncate', old)
            files[old] = bytearray()
        elif what < 0.88 and old:
            do(True, 'rm', old)
            del files[old]
        elif what < 0.97 and old:
            if taken(path):
                continue
            do(True, 'mv', old, path)
            files[path] = files.pop(old)
        elif what < 0.985:
            full = sorted(d for d in directories if d)
            if full:
                d = rng.choice(full)
                empty = not any(p.startswith(d + '/') for p in list(files) + sorted(directories))
                do(empty, 'rm', d)
                if empty:
                    directories.remove(d)
        else:
            do(True, 'sync')
    do(True, 'mkdir', '/grows')     # more entries than one cluster holds, then none
    for i in range(400):
        do(True, 'create', '/grows/a file with a name of some length %d' % i)
        files['/grows/a file with a name of some length %d' % i] = bytearray()
    for i in range(0, 400, 2):
        do(True, 'rm', '/grows/a file with a name of some length %d' % i)
        del files['/grows/a file with a name of some length %d' % i]
    directories.add('/grows')
    for bad in ('what?', 'a:b', 'ends in a dot.', 'ends in a space ', 'b' * 300):
        do(False, 'create', '/' + bad)
    do(False, 'create', '/F1.TXT') if '/f1.txt' in files else None
    r = subprocess.run([TOOL, mark, 'change', blob], input='\n'.join(lines).encode() + b'\n', stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE)
    wrong = []
    if r.returncode != 0:
        wrong.append(r.stderr.decode('latin1')[-3000:])
    said = re.findall(rb'^(\d+): (ok|no)$', r.stdout, re.M)
    for i, ok in enumerate(expect):
        if i >= len(said) or (said[i][1] == b'ok') != ok:
            wrong.append('step %d, %s: %s' % (i + 1, lines[i], said[i] if i < len(said) else 'nothing'))
            break
    report('%s: %d changes' % (name, len(lines)), wrong)
    want = dict(was)
    for path in directories - {''}:
        want[b'/'.join(shown(p) for p in path.split('/'))] = ('d', b'')
    for path, content_now in files.items():
        want[b'/'.join(shown(p) for p in path.split('/'))] = ('f', b'%d %08x' % (len(content_now), zlib.crc32(content_now)))
    compare(name + ', changed, as we see it', mark, want, full=False)
    try:
        said = run('fsck.exfat', '-n', mark)
        wrong = [said] if 'clean' not in said else []
    except RuntimeError as e:
        wrong = [str(e)]
    report(name + ', changed: fsck.exfat', wrong)
    with Mounted(mark, EXFAT) as top:
        theirs = truth(top, False)
    wrong = ['%s: is %s, should be %s' % (p.decode('utf-8', 'replace'), theirs.get(p), want.get(p))
             for p in sorted(set(want) | set(theirs)) if want.get(p) != theirs.get(p)]
    report(name + ', changed, as another driver sees it', wrong)
    os.remove(mark)
    os.remove(blob)


# ---- Encrypted disks -------------------------------------------------------------------------

LUKSTOOL = os.path.join(HERE, '..', 'build', 'unit', 'lukstool')
SECRET = 'correct horse \u00e9'
LUKS_KINDS = {
    'luks1':            ['--type', 'luks1', '--pbkdf-force-iterations', '2000'],
    'luks1-sha1-128':   ['--type', 'luks1', '--hash', 'sha1', '-s', '256', '--pbkdf-force-iterations', '1500'],
    'luks1-sha512':     ['--type', 'luks1', '--hash', 'sha512', '--pbkdf-force-iterations', '1000'],
    'luks2':            ['--pbkdf', 'argon2id', '--pbkdf-memory', '40000', '--pbkdf-parallel', '4', '--pbkdf-force-iterations', '4'],
    'luks2-argon2i':    ['--pbkdf', 'argon2i', '--pbkdf-memory', '33333', '--pbkdf-parallel', '3', '--pbkdf-force-iterations', '5'],
    'luks2-pbkdf2':     ['--pbkdf', 'pbkdf2', '--hash', 'sha512', '--pbkdf-force-iterations', '1000', '-s', '256', '--sector-size', '4096'],
}


def lukstool(*command):
    r = subprocess.run([LUKSTOOL] + [str(c) for c in command], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.returncode, (r.stdout + r.stderr[-3000:]).decode('utf-8', 'replace').strip()


def make_luks(work, name):
    """Made by cryptsetup, opened by us: the same key, and only for its passphrases."""
    image = blank(os.path.join(work, name + '.img'), 40)
    secret, key = image + '.secret', image + '.key'
    with open(secret, 'w') as f:
        f.write(SECRET)
    options = LUKS_KINDS[name]
    run('cryptsetup', 'luksFormat', '-q', *options, '--key-file', secret, image)
    with open(secret + '2', 'w') as f:
        f.write('another')
    cost = options[options.index('--pbkdf-force-iterations'):][:2]
    if '--pbkdf' in options:
        cost += options[options.index('--pbkdf'):options.index('--pbkdf-force-iterations')]
        cost = [c for i, c in enumerate(cost) if c not in ('--hash', 'sha512')]
    run('cryptsetup', 'luksAddKey', '-q', *cost, '--key-file', secret, image, secret + '2')
    run('cryptsetup', 'luksDump', '-q', '--dump-volume-key', '--volume-key-file', key, '--key-file', secret, image)
    want = open(key, 'rb').read().hex()
    wrong = []
    for word in (SECRET, 'another'):
        code, said = lukstool(image, 'open', word)
        if code != 0 or said.split()[4] != want:
            wrong.append('with %s: %s' % (word, said))
    code, said = lukstool(image, 'open', 'wrong')
    if code != 1 or 'not its passphrase' not in said:
        wrong.append('with a wrong passphrase: %s' % said)
    if name.startswith('luks2'):        # the first header is lost: there is a second
        with open(image, 'r+b') as f:
            f.write(bytes(4096))
        code, said = lukstool(image, 'open', SECRET)
        if code != 0 or said.split()[4] != want:
            wrong.append('from the second header: %s' % said)
    report(name + ': cryptsetup makes it, we open it', wrong)
    if name in ('luks1', 'luks2-pbkdf2'):       # (those that take no time to try)
        code, said = lukstool(image, 'damage', 1, 40)
        report(name + ': damaged headers', [] if code == 0 else [said])
    return image


def luks_contents(work, name, sector, seed):
    """A disk that cryptsetup encrypted: what is on it is right too."""
    image = blank(os.path.join(work, name + '.img'), 60)
    secret = image + '.secret'
    with open(secret, 'w') as f:
        f.write(SECRET)
    run('mke2fs', '-q', '-F', '-t', 'ext4', '-b', '4096', image, '50M')
    with Mounted(image, EXT) as top:
        fill(top, random.Random(seed), True, many=300, big=2 << 20)
        want = truth(top, True)
    run('cryptsetup', 'reencrypt', '--encrypt', '-q', '--type', 'luks2', '--reduce-device-size', '8M', '--sector-size', sector,
        '--pbkdf', 'pbkdf2', '--pbkdf-force-iterations', '1000', '--key-file', secret, image)
    code, said = lukstool(image, 'decrypt', SECRET)
    if code != 0:
        report(name, [said])
    else:
        compare(name + ': what cryptsetup encrypted', image, want)
    return image


def our_luks(work, name, mib):
    """Made by us, with an empty file system in it: cryptsetup and e2fsck look at it."""
    image = blank(os.path.join(work, name + '.img'), mib)
    secret = image + '.secret'
    with open(secret, 'w') as f:
        f.write(SECRET)
    code, said = lukstool(image, 'format', SECRET, 32768)
    wrong = [said] if code else []
    if not wrong:
        run('cryptsetup', 'open', '--test-passphrase', '--key-file', secret, image)
        if probe(image)[0] != 'luks':
            wrong.append('fsprobe.c does not know it')
        lukstool(image, 'decrypt', SECRET)
        inside = image + '.inside'                      # without what followed it on the disk
        shutil.copyfile(image, inside)
        run('e2fsck', '-f', '-n', inside)
        if probe(inside) != ['ext3' if mib >= 40 else 'ext2', 'inos-data', '1']:
            wrong.append('inside is %s' % probe(inside))
        os.remove(inside)
    report(name + ': we make it, cryptsetup opens it', wrong)
    return image


def our_ext(work, name):
    wrong = []
    for mib in (1, 9, 33, 129, 600, 5000):
        image = blank(os.path.join(work, '%s-%d.img' % (name, mib)), mib)
        code, said = lukstool(image, 'mkfs', 'inos-data')
        if code:
            wrong.append('%d MiB: %s' % (mib, said))
            continue
        try:
            run('e2fsck', '-f', '-n', image)
            with Mounted(image, EXT) as top:            # and Linux writes to it
                with open(os.path.join(top, 'file'), 'wb') as f:
                    f.write(bytes(100000))
            run('e2fsck', '-f', '-n', image)
        except RuntimeError as e:
            wrong.append('%d MiB: %s' % (mib, e))
        os.remove(image)
    report(name + ': empty file systems that we make', wrong)


def small_for_damage(work, kind, seed):
    """Little disks, so that a random byte often matters."""
    rng = random.Random(seed)
    image = blank(os.path.join(work, 'damage-%s.img' % kind), 24)
    if kind == 'ntfs':
        run('mkntfs', '-q', '-F', '-c', 4096, image)
        how = NTFS
    elif kind == 'exfat':
        run('mkfs.exfat', '-c', 4096, image)
        how = EXFAT
    else:
        run('mke2fs', '-q', '-F', '-t', kind, '-b', 1024, '-J', 'size=1', '-N', 512, image)
        how = ['mount', '-o', 'loop,commit=1']
    with Mounted(image, how) as top:
        inside = top
        if kind == 'ntfs':
            inside = os.path.join(top, 'packed')
            os.mkdir(inside)
            os.setxattr(inside, 'system.ntfs_attrib_be', (0x810).to_bytes(4, 'big'))
        for i in range(60):
            with open(os.path.join(inside if i % 2 else top, 'a file called %d' % i), 'wb') as f:
                f.write(content(rng, rng.choice([10, 600, 5000, 40000]), 'text'))
        with open(os.path.join(top, 'turns'), 'wb') as a, open(os.path.join(top, 'turns 2'), 'wb') as b:
            for i in range(40):
                for f in (a, b):
                    f.write(content(rng, 5000, 'random'))
                    f.flush()
                    os.fsync(f.fileno())
        if kind.startswith('ext'):
            os.symlink('x' * 100, os.path.join(top, 'link'))
            os.sync()
            shutil.copyfile(image, image + '.dirty')
    if kind.startswith('ext'):
        os.replace(image + '.dirty', image)         # with a journal that has something in it
    return image


def damage(work, kind, seed, rounds):
    image = small_for_damage(work, kind, seed)

    def part(k):
        each = rounds // 4 + 1
        return subprocess.run([TOOL, image, 'damage', str(seed), str(each), str(k * each)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    with ThreadPoolExecutor(4) as pool:
        wrong = [(r.stdout + r.stderr).decode('latin1')[-4000:] for r in pool.map(part, range(4)) if r.returncode != 0]
    report('%s: %d damaged disks (seed %d)' % (kind, rounds, seed), wrong)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--only', default='', help='only the tests with this in their name')
    p.add_argument('--damage', type=int, default=2000)
    p.add_argument('--seed', type=int, default=1)
    p.add_argument('--keep', help='leave the disks in this directory')
    args = p.parse_args()
    if os.geteuid() != 0:
        os.execvp('sudo', ['sudo', '-E', sys.executable] + sys.argv)
    work = args.keep or tempfile.mkdtemp(prefix='fstest-')
    os.makedirs(work, exist_ok=True)
    jobs = [(n, lambda n=n: make_ext(work, n, args.seed)) for n in EXT_KINDS]
    jobs += [(n + '-dirty', lambda n=n: dirty_ext(work, n, args.seed)) for n in ('ext3-2k', 'ext4', 'ext4-1k', 'ext4-meta-bg')]
    jobs += [('ntfs-%d' % c, lambda c=c: make_ntfs(work, 'ntfs-%d' % c, c, args.seed)) for c in (512, 4096, 65536)]
    jobs += [('exfat-%d' % c, lambda c=c: make_exfat(work, 'exfat-%d' % c, c, args.seed)) for c in (512, 4096, 131072)]
    jobs += [(n, lambda n=n: make_luks(work, n)) for n in LUKS_KINDS]
    jobs += [('luks-contents-%d' % s, lambda s=s: luks_contents(work, 'luks-contents-%d' % s, s, args.seed)) for s in (512, 4096)]
    jobs += [('luks-ours-%d' % m, lambda m=m: our_luks(work, 'luks-ours-%d' % m, m)) for m in (3, 12, 60, 600)]
    jobs += [('mkfs', lambda: our_ext(work, 'mkfs'))]
    jobs = [j for j in jobs if args.only in j[0]]

    def one(job):
        try:
            image = job[1]()
            if image and not args.keep:
                os.remove(image)
        except Exception as e:
            report(job[0], [str(e)])
    try:
        with ThreadPoolExecutor(4) as pool:
            list(pool.map(one, jobs))
        for kind in ('ext4', 'ext3', 'ntfs', 'exfat'):
            if args.damage and args.only in 'damage-' + kind:
                damage(work, kind, args.seed, args.damage)
    finally:
        if not args.keep:
            shutil.rmtree(work, ignore_errors=True)
    print('fstest: %s' % ('%d FAILED: %s' % (len(failures), ', '.join(failures)) if failures else 'all passed'))
    sys.exit(1 if failures else 0)


if __name__ == '__main__':
    main()
