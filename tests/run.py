#!/usr/bin/env python3
# Copyright 2026, the bfs-macos authors.
# SPDX-License-Identifier: MIT
"""Tests bfs-macos with volumes made by bfs_shell of RenkuOS.

Set BFS_SHELL to bfs_shell, or RENKU_SOURCE to a tree in which it has been
built. Set BFS_MACOS to test another build of bfs-macos.
"""

import fcntl
import glob
import hashlib
import os
import shutil
import signal
import socket
import stat
import struct
import subprocess
import tempfile
import time
import unicodedata
import unittest

from big_endian import to_big_endian

TOP = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE = os.environ.get('RENKU_SOURCE', os.path.join(TOP, '../Source'))
PROGRAM = os.environ.get('BFS_MACOS', TOP + '/objects/bfs-macos')
TIMEOUT = 60


def find_shell():
    shell = os.environ.get('BFS_SHELL')
    if shell:
        return shell
    found = glob.glob(
        SOURCE + '/generated*/objects/darwin/*/release/tools/bfs_shell/bfs_shell')
    if not found:
        raise SystemExit('bfs_shell not found: build it with '
                         '"jam -q \'<build>bfs_shell\'" or set BFS_SHELL')
    return found[0]


SHELL = find_shell()
SHELL_ENV = dict(os.environ, DYLD_LIBRARY_PATH=os.path.normpath(
    SHELL.split('/objects/')[0] + '/objects/darwin/lib'))


def wait_for(condition, what):
    deadline = time.monotonic() + TIMEOUT
    while not condition():
        if time.monotonic() > deadline:
            raise AssertionError('timed out waiting for ' + what)
        time.sleep(0.05)


def run(*arguments, check=True):
    result = subprocess.run((PROGRAM,) + arguments, capture_output=True,
                            timeout=TIMEOUT)
    if check and result.returncode != 0:
        raise AssertionError('%s failed: %s' % (arguments, result.stderr))
    return result


def make_volume(path, size, name, block_size=2048, options=''):
    with open(path, 'wb') as file:
        file.truncate(size)
    subprocess.run([SHELL, '--initialize', path, name,
                    'block_size %d%s' % (block_size, options)], env=SHELL_ENV, check=True,
                   capture_output=True, timeout=TIMEOUT)


def shell(path, *commands):
    result = subprocess.run([SHELL, path], env=SHELL_ENV, check=True,
                            input='\n'.join(commands + ('quit', '')).encode(),
                            capture_output=True, timeout=TIMEOUT)
    output = (result.stdout + result.stderr).decode(errors='replace')
    if 'rror' in output:
        raise AssertionError('bfs_shell: ' + output)
    return output


def digest(path):
    result = hashlib.sha256()
    with open(path, 'rb') as file:
        while True:
            data = file.read(1 << 20)
            if not data:
                return result.hexdigest()
            result.update(data)


def tree(root, times=False):
    """Everything there is to know about the files below a directory."""
    result = {}

    def fail(error):
        raise error

    for directory, directories, files in os.walk(root, onerror=fail):
        for name in directories + files:
            path = os.path.join(directory, name)
            info = os.lstat(path)
            entry = [stat.S_IFMT(info.st_mode)]
            if stat.S_ISLNK(info.st_mode):
                entry.append(os.readlink(path))
            else:
                entry.append(stat.S_IMODE(info.st_mode))
            if stat.S_ISREG(info.st_mode):
                entry += [info.st_size, digest(path)]
            if times:
                entry.append(int(info.st_mtime))
            result[os.path.relpath(path, root)] = entry
    return result


def mounts():
    return subprocess.run(['/sbin/mount'], capture_output=True,
                          check=True).stdout.decode()


def server_pids(directory):
    result = subprocess.run(['/usr/bin/pgrep', '-f', '_serve .*' + directory],
                            capture_output=True)
    return [int(pid) for pid in result.stdout.split()]


class Mounted:
    def __init__(self, device, directory, *options):
        self.directory = os.path.realpath(directory)
        run('mount', *options, device, self.directory)

    def is_mounted(self):
        return ' on ' + self.directory + ' (' in mounts()

    def is_gone(self):
        return not self.is_mounted() and not server_pids(self.directory)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.is_mounted():
            subprocess.run(['/sbin/umount', '-f', self.directory],
                           capture_output=True)
        wait_for(self.is_gone, 'the server to end')


def make_files(root):
    def write(name, data):
        with open(os.path.join(root, name), 'wb') as file:
            file.write(data)

    os.makedirs(root)
    for size in (0, 1, 511, 512, 2047, 2048, 2049, 4096, 65535, 65537,
                 1000003):
        write('size-%d' % size, os.urandom(size))
    # needs indirect blocks
    write('large', os.urandom(1 << 20) * 40)
    write('script', b'#!/bin/sh\necho it runs\n')
    os.chmod(root + '/script', 0o755)
    os.chmod(root + '/size-1', 0o600)

    os.makedirs(root + '/many')
    for i in range(3000):
        write('many/a file with a rather long name, number %d' % i,
              b'%d' % i)
    os.makedirs(root + '/' + '/'.join('deep%d' % i for i in range(20)))
    os.makedirs(root + '/empty')

    os.symlink('size-1', root + '/link')
    os.symlink('many', root + '/directory link')
    os.symlink('/'.join(['nowhere'] * 40), root + '/long link')

    write(unicodedata.normalize('NFC', 'composed é'), b'composed')
    write(unicodedata.normalize('NFD', 'decomposed é'), b'decomposed')
    write('x' * 255, b'longest name')

    # What libroot_build makes a typed attribute from.
    for name, kind, data in (('BEOS:TYPE', b'CSTR', b'text/plain\0'),
                             ('test:large', b'RAWT', b'0123456789' * 400)):
        value = struct.pack('<I', int.from_bytes(kind, 'big')) + data
        subprocess.run(['/usr/bin/xattr', '-wx', 'user.haiku.' + name,
                        value.hex(), root + '/script'], check=True)


class Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = os.path.realpath(tempfile.mkdtemp(prefix='bfs-macos-'))
        cls.files = cls.temporary + '/files'
        make_files(cls.files)
        cls.image = cls.temporary + '/volume.img'
        make_volume(cls.image, 256 << 20, 'Test Volume')
        shell(cls.image, 'cp -r :%s /myfs/' % cls.files)
        cls.expected = tree(cls.files)

    @classmethod
    def tearDownClass(cls):
        if cls.temporary not in mounts():
            shutil.rmtree(cls.temporary)

    def setUp(self):
        self.directory = tempfile.mkdtemp(dir=self.temporary)

    def test_contents(self):
        before = digest(self.image)
        with Mounted(self.image, self.directory):
            self.assertEqual(tree(self.directory + '/files'), self.expected)
            self.assertIn('it runs', subprocess.run(
                [self.directory + '/files/script'], check=True,
                capture_output=True).stdout.decode())
            # at the end of the file, and beyond
            with open(self.directory + '/files/size-2049', 'rb') as file:
                file.seek(2048)
                self.assertEqual(len(file.read(100)), 1)
                file.seek(5000)
                self.assertEqual(file.read(100), b'')
        self.assertEqual(digest(self.image), before)

    def test_block_sizes(self):
        for size in (1024, 4096, 8192):
            with self.subTest(size=size):
                image = '%s/block-%d.img' % (self.temporary, size)
                make_volume(image, 256 << 20, 'Blocks', size)
                shell(image, 'cp -r :%s /myfs/' % self.files)
                with Mounted(image, self.directory):
                    self.assertEqual(tree(self.directory + '/files'),
                                     self.expected)

    def test_unicode_names(self):
        with Mounted(self.image, self.directory):
            for name in ('composed é', 'decomposed é'):
                for form in ('NFC', 'NFD'):
                    path = '%s/files/%s' % (
                        self.directory, unicodedata.normalize(form, name))
                    with open(path) as file:
                        self.assertEqual(file.read(), name.split()[0])

    def test_is_read_only(self):
        with Mounted(self.image, self.directory):
            path = self.directory + '/files/'
            for attempt in (lambda: open(path + 'new', 'w'),
                            lambda: open(path + 'size-1', 'r+'),
                            lambda: os.unlink(path + 'size-1'),
                            lambda: os.mkdir(path + 'new'),
                            lambda: os.rename(path + 'size-1', path + 'new'),
                            lambda: os.chmod(path + 'size-1', 0o777)):
                with self.assertRaises(OSError):
                    attempt()

    def test_attributes(self):
        listing = run('attrs', self.image, '/files/script').stdout.decode()
        self.assertEqual(sorted(line.split() for line in listing.splitlines()),
                         [['CSTR', '11', 'BEOS:TYPE'],
                          ['RAWT', '4000', 'test:large']])
        self.assertEqual(run('attrs', self.image, '/files/script',
                             'BEOS:TYPE').stdout, b'text/plain\0')
        self.assertEqual(run('attrs', self.image, '/files/script',
                             'test:large').stdout, b'0123456789' * 400)
        result = run('attrs', self.image, '/files/script', 'none', check=False)
        self.assertNotEqual(result.returncode, 0)

    def test_cat(self):
        for name in ('size-0', 'size-1000003', 'large'):
            with open(self.files + '/' + name, 'rb') as file:
                self.assertEqual(
                    run('cat', self.image, '/files/' + name).stdout,
                    file.read())

    def test_dirty_journal(self):
        few = self.temporary + '/few'
        os.makedirs(few)
        for i in range(200):
            with open('%s/%d' % (few, i), 'w') as file:
                file.write(str(i) * 1000)

        before = self.temporary + '/before.img'
        make_volume(before, 64 << 20, 'Dirty')
        shell(before, 'cp -r :%s /myfs/' % few)

        # Changes that only concern metadata, all of which is in the log.
        after = self.temporary + '/after.img'
        shutil.copyfile(before, after)
        shell(after, 'mv /myfs/few /myfs/moved', 'rm /myfs/moved/7',
              *['mkdir /myfs/late%d' % i for i in range(200)])

        # As if the system had crashed when the log was written, but none of
        # the blocks in it: the old volume with the new log.
        dirty = self.temporary + '/dirty.img'
        shutil.copyfile(before, dirty)
        with open(after, 'rb') as source, open(dirty, 'r+b') as target:
            block = bytearray(source.read(1024)[512:])
            block_size, = struct.unpack_from('<I', block, 40)
            group_shift, = struct.unpack_from('<I', block, 76)
            group, start, length = struct.unpack_from('<IHH', block, 88)
            log_end, = struct.unpack_from('<Q', block, 104)

            target.seek(512)
            old_block = bytearray(target.read(512))
            log_start, = struct.unpack_from('<Q', old_block, 96)
            self.assertLess(log_start, log_end, 'the log must not wrap')
            old_block[84:88] = struct.pack('<I', 0x44495254)
            old_block[104:112] = struct.pack('<Q', log_end)
            target.seek(512)
            target.write(old_block)

            log = ((group << group_shift) + start) * block_size
            source.seek(log)
            target.seek(log)
            target.write(source.read(length * block_size))

        self.assertIn('dirty', run('list', dirty).stdout.decode())
        self.assertIn('clean', run('list', after).stdout.decode())
        unchanged = digest(dirty)
        other = tempfile.mkdtemp(dir=self.temporary)
        with Mounted(dirty, self.directory), Mounted(after, other):
            expected = tree(other, times=True)
            self.assertEqual(tree(self.directory, times=True), expected)
        self.assertIn('late199', expected)
        self.assertNotIn('moved/7', expected)
        self.assertEqual(digest(dirty), unchanged)

    def test_partitions(self):
        small = self.temporary + '/small.img'
        make_volume(small, 16 << 20, 'Partition')
        with open(small, 'rb') as file:
            volume = file.read()
        sectors = len(volume) // 512

        def entry(kind, start, count):
            return struct.pack('<B3xB3xII', 0, kind, start, count)

        def table(*entries):
            return (bytes(446) + b''.join(entries)).ljust(510, b'\0') \
                + b'\x55\xaa'

        # A primary partition, and two logical ones in an extended one.
        unit = sectors + 2048
        mbr = self.temporary + '/mbr.img'
        with open(mbr, 'wb') as file:
            file.write(table(entry(0xeb, 2048, sectors),
                             entry(0x0f, unit + 2048, 2 * unit)))
            file.seek(2048 * 512)
            file.write(volume)
            for i in range(2):
                start = unit + 2048 + i * unit
                link = entry(0x05, unit, unit) if i == 0 else bytes(16)
                file.seek(start * 512)
                file.write(table(entry(0xeb, 2048, sectors), link))
                file.seek((start + 2048) * 512)
                file.write(volume)

        gpt = self.temporary + '/gpt.img'
        with open(gpt, 'wb') as file:
            file.write(table(entry(0xee, 1, 0xffffffff)))
            file.write((b'EFI PART' + bytes(64)
                        + struct.pack('<QII', 2, 128, 128)).ljust(512, b'\0'))
            file.seek(2 * 512 + 2 * 128)
            file.write(b'\1' * 32
                       + struct.pack('<QQ', 2048, 2048 + sectors - 1))
            file.seek(2048 * 512)
            file.write(volume)

        def partitions(image):
            lines = run('list', image).stdout.decode().splitlines()[1:]
            return [line.split()[0] for line in lines]

        self.assertEqual(partitions(small), ['-'])
        self.assertEqual(partitions(mbr), ['1', '5', '6'])
        self.assertEqual(partitions(gpt), ['3'])
        self.assertNotEqual(run('ls', mbr, check=False).returncode, 0)
        with Mounted(mbr, self.directory, '-p', '6'):
            self.assertEqual(os.listdir(self.directory), [])

    def test_iso(self):
        # BeOS CDs with a BFS volume somewhere after an ISO 9660 file system
        with open(self.image, 'rb') as file:
            volume = file.read()
        iso = bytearray(1527 * 2048)
        iso[16 * 2048:16 * 2048 + 6] = b'\1CD001'
        path = self.temporary + '/cd.iso'
        with open(path, 'wb') as file:
            file.write(iso + volume + bytes(4096))
        with Mounted(path, self.directory):
            self.assertEqual(tree(self.directory + '/files'), self.expected)

        # not when it is cut off, or without the ISO 9660 file system
        with open(path, 'wb') as file:
            file.write(iso + volume[:-2048])
        self.assertNotEqual(run('list', path, check=False).returncode, 0)
        with open(path, 'wb') as file:
            file.write(bytes(len(iso)) + volume)
        self.assertNotEqual(run('list', path, check=False).returncode, 0)
        os.unlink(path)

    @unittest.skipUnless(shutil.which('qemu-img'), 'needs qemu-img')
    def test_qcow2(self):
        def convert(name, *options):
            path = '%s/%s.qcow2' % (self.temporary, name)
            subprocess.run(['qemu-img', 'convert', '-O', 'qcow2', *options,
                            self.image, path], check=True,
                           capture_output=True, timeout=TIMEOUT)
            return path

        for name, options in (
                ('plain', ()),
                ('version-2', ('-o', 'compat=0.10')),
                ('compressed', ('-c',)),
                ('small-clusters', ('-c', '-o', 'cluster_size=512')),
                ('large-clusters', ('-o', 'cluster_size=2M'))):
            with self.subTest(name):
                path = convert(name, *options)
                before = digest(path)
                with Mounted(path, self.directory):
                    self.assertEqual(tree(self.directory + '/files'),
                                     self.expected)
                self.assertEqual(digest(path), before)

        plain = self.temporary + '/plain.qcow2'
        overlay = self.temporary + '/overlay.qcow2'
        subprocess.run(['qemu-img', 'create', '-f', 'qcow2', '-F', 'qcow2',
                        '-b', plain, overlay], check=True,
                       capture_output=True)
        zstd = convert('zstd', '-c', '-o', 'compression_type=zstd')
        for path in (overlay, zstd):
            self.assertIn(b'not supported',
                          run('list', path, check=False).stderr)

        # Damaged ones may fail, but not crash.
        with open(plain, 'rb') as file:
            data = file.read(1 << 20)
        for position in list(range(4, 104, 4)) + [0x30000, 0x40000]:
            for value in (b'\xff' * 4, b'\0\0\0\1'):
                damaged = bytearray(data)
                damaged[position:position + 4] = value
                path = self.temporary + '/damaged.qcow2'
                with open(path, 'wb') as file:
                    file.write(damaged)
                self.assertIn(run('list', path, check=False).returncode,
                              (0, 1))

    def test_big_endian(self):
        """A volume as BeOS for PowerPC has it, on a disk of a Mac."""
        image = self.temporary + '/little.img'
        # The conversion does not know the trees of the indices.
        make_volume(image, 256 << 20, 'PowerPC', options='; noindex')
        shell(image, 'cp -r :%s /myfs/' % self.files)
        with open(image, 'rb') as file:
            volume = bytearray(file.read())
        to_big_endian(volume)

        start = 128
        path = self.temporary + '/big.img'
        with open(path, 'wb') as file:
            file.write(b'ER' + struct.pack('>HI', 512, start))
            for i, (kind, first, count) in enumerate((
                    (b'Apple_partition_map', 1, 63),
                    (b'Apple_Free', 64, 64),
                    (b'Be_BFS', start, len(volume) // 512))):
                file.seek((i + 1) * 512)
                file.write(b'PM\0\0' + struct.pack('>III', 3, first, count)
                           + bytes(32) + kind)
            file.seek(start * 512)
            file.write(volume)

        line = run('list', path).stdout.decode().splitlines()[1].split()
        self.assertEqual((line[0], line[3:]), ('3', ['big', 'clean', 'PowerPC']))
        with Mounted(path, self.directory):
            self.assertEqual(tree(self.directory + '/files'), self.expected)
        self.assertEqual(run('attrs', path, '/files/script').stdout,
                         run('attrs', self.image, '/files/script').stdout)
        for name, data in (('BEOS:TYPE', b'text/plain\0'),
                           ('test:large', b'0123456789' * 400)):
            self.assertEqual(run('attrs', path, '/files/script', name).stdout,
                             data)

        # The journal cannot be replayed, which must not go unnoticed.
        with open(path, 'r+b') as file:
            file.seek(start * 512 + 104)
            log_end, = struct.unpack('>Q', file.read(8))
            file.seek(-8, os.SEEK_CUR)
            file.write(struct.pack('>Q', log_end + 1))
        self.assertIn(b'could not be replayed', run('ls', path).stderr)

    def test_logs(self):
        files = {
            'system/var/log/syslog': b'KERN: a line\n' * 10000,
            'system/var/log/sub/other.log': b'more',
            'home/Desktop/Tracker-1-debug.report': b'a crash',
            'home/Desktop/letter.txt': b'private',
            'home/results/test.txt': b'passed',
            'system/settings/kernel/drivers/kernel': b'syslog_debug_output true',
            'system/settings/network/wireless_networks': b'password',
            'system/packages/b-1.hpkg': b'', 'system/packages/a-1.hpkg': b'',
        }
        source = tempfile.mkdtemp(dir=self.temporary)
        for name, data in files.items():
            path = source + '/' + name
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'wb') as file:
                file.write(data)
        # Volumes are not to be trusted.
        os.symlink('/etc/passwd', source + '/system/var/log/link')
        os.symlink('/etc', source + '/outside')
        image = self.temporary + '/logs.img'
        make_volume(image, 32 << 20, 'Logs')
        shell(image, *('cp -r :%s/%s /myfs/' % (source, name)
                       for name in ('system', 'home')),
              'ln -s /etc /myfs/outside')

        expected = {name: data for name, data in files.items()
                    if 'letter' not in name and 'network' not in name
                    and 'results' not in name and 'packages' not in name}
        expected['packages.txt'] = b'a-1.hpkg\nb-1.hpkg\n'

        def saved(*arguments):
            target = tempfile.mkdtemp(dir=self.temporary)
            result = run('logs', *arguments, target)
            directory, = glob.glob(target + '/BFS logs *')
            found = {}
            for path, _, names in os.walk(directory):
                for name in names:
                    name = os.path.join(path, name)
                    self.assertFalse(os.path.islink(name))
                    with open(name, 'rb') as file:
                        found[os.path.relpath(name, directory)] = file.read()
            return found, result.stderr

        self.assertEqual(saved(image), (expected, b''))
        self.assertNotIn('bfs-logs', mounts())
        with Mounted(image, self.directory):
            self.assertEqual(saved(self.directory), (expected, b''))
            found, errors = saved('-a', 'home/results', '-a', '/outside/passwd',
                                  '-a', '../../etc/passwd', self.directory)
        self.assertEqual(found, dict(expected, **{
            'home/results/test.txt': b'passed'}))
        self.assertEqual(errors.count(b'not found'), 2)

        # nothing is left if there are none
        target = tempfile.mkdtemp(dir=self.temporary)
        self.assertNotEqual(run('logs', self.image, target,
                                check=False).returncode, 0)
        self.assertEqual(os.listdir(target), [])

    def test_not_a_volume(self):
        path = self.temporary + '/garbage'
        with open(path, 'wb') as file:
            file.write(os.urandom(1 << 20))
        for device in (path, '/dev/null', self.temporary, path + '-missing'):
            self.assertNotEqual(
                run('mount', device, self.directory, check=False).returncode,
                0)

    def test_open_descriptor(self):
        # A disk that the helper has opened, and that we may not open.
        path = self.temporary + '/private.img'
        shutil.copyfile(self.image, path)
        with open(path, 'rb') as file:
            os.chmod(path, 0)
            self.assertNotEqual(run('list', path, check=False).returncode, 0)
            # as the helper does, not 3, which _serve needs for its socket
            descriptor = fcntl.fcntl(file, fcntl.F_DUPFD, 9)
            try:
                subprocess.run([PROGRAM, 'mount', '/dev/fd/%d' % descriptor,
                                self.directory], pass_fds=[descriptor],
                               check=True, capture_output=True,
                               timeout=TIMEOUT)
            finally:
                os.close(descriptor)
        try:
            self.assertEqual(tree(self.directory + '/files'), self.expected)
        finally:
            subprocess.run([PROGRAM, 'unmount', self.directory], check=True)
            wait_for(lambda: not server_pids(self.directory),
                     'the server to end')

    def test_server_crash(self):
        with Mounted(self.image, self.directory) as mounted:
            self.assertEqual(len(server_pids(self.directory)), 1)
            os.kill(server_pids(self.directory)[0], signal.SIGKILL)
            wait_for(mounted.is_gone, 'the dead volume to be unmounted')

    def test_access(self):
        listener = socket.create_server(('127.0.0.1', 0))
        # _serve expects its socket as descriptor 3.
        server = subprocess.Popen(
            ['/bin/sh', '-c', 'exec "$@" 3<&%d' % listener.fileno(), 'sh',
             PROGRAM, '_serve', self.image, '0', str(os.getuid()), '20',
             '/nowhere'], pass_fds=[listener.fileno()],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            self._check_access(listener.getsockname())
            self.assertIsNone(server.poll())
        finally:
            server.kill()
            server.wait()
            listener.close()

    def _check_access(self, address):
        def opaque(data):
            return struct.pack('>I', len(data)) + data \
                + bytes(-len(data) % 4)

        def call(program, procedure, arguments, user=os.getuid(), flavor=1):
            credentials = struct.pack('>I', 0) + opaque(b'test') \
                + struct.pack('>III', user, 20, 0)
            message = struct.pack('>7I', 7, 0, 2, program, 3, procedure,
                                  flavor) \
                + opaque(credentials if flavor else b'') \
                + struct.pack('>II', 0, 0) + arguments
            with socket.create_connection(address, TIMEOUT) as connection:
                connection.sendall(
                    struct.pack('>I', 0x80000000 | len(message)) + message)
                header = connection.recv(4, socket.MSG_WAITALL)
                length = struct.unpack('>I', header)[0] & 0x7fffffff
                return connection.recv(length, socket.MSG_WAITALL)

        denied = struct.pack('>5I', 7, 1, 1, 1, 5)
        accepted = struct.pack('>6I', 7, 1, 0, 0, 0, 0)
        mount, nfs = 100005, 100003

        self.assertEqual(call(mount, 1, opaque(b'/'), os.getuid() + 1), denied)
        self.assertEqual(call(mount, 1, opaque(b'/'), flavor=0), denied)

        # The root handle is given out once.
        reply = call(mount, 1, opaque(b'/'))
        self.assertEqual(reply[:28], accepted + struct.pack('>I', 0))
        handle = reply[32:32 + struct.unpack('>I', reply[28:32])[0]]
        self.assertEqual(call(mount, 1, opaque(b'/')),
                         accepted + struct.pack('>I', 13))

        self.assertEqual(call(nfs, 1, opaque(handle))[24:32],
                         struct.pack('>II', 0, 2))
        self.assertEqual(call(nfs, 1, opaque(handle), os.getuid() + 1), denied)
        forged = bytes([handle[0] ^ 1]) + handle[1:]
        self.assertEqual(call(nfs, 1, opaque(forged)),
                         accepted + struct.pack('>I', 10001))

        # Malformed calls and records must not stop the server.
        for procedure in range(23):
            for data in (b'', b'\xff' * 4, opaque(handle),
                         opaque(handle) + b'\xff' * 32, os.urandom(64)):
                if procedure != 0:
                    call(nfs, procedure, data)
        for data in (b'\xff' * 8, b'\x80\0\0\0', b'\0\0\0\0',
                     b'\x80\0\0\4abcd', b'\x80\0\1\0abc'):
            with socket.create_connection(address, TIMEOUT) as connection:
                connection.sendall(data)
        self.assertEqual(call(nfs, 0, b''), accepted)


if __name__ == '__main__':
    unittest.main()
