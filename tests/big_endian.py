# Copyright 2026, the bfs-macos authors.
# SPDX-License-Identifier: MIT
"""Turns a little endian BFS volume into one like BeOS for PowerPC made them.

This knows the format on its own, rather than using the BFS code that is to be
tested with the result. Indices are not supported.
"""

import stat
import struct

RUN = 'IHH'
SUPER_BLOCK = 'IIIIQQIIIIII' + RUN + 'QQI' + RUN + RUN
INODE = 'I' + RUN + 'IIIIQQ' + RUN + RUN + 'III'
STREAM = RUN * 12 + 'Q' + RUN + 'Q' + RUN + 'QQ'
INODE_SIZE = 232
NODE_SIZE = 1024
LONG_SYMLINK = 0x40
NONE = 0xffffffffffffffff
FREE = 0xfffffffffffffffe


def swap(data, position, layout):
    """Swaps what is described by layout, and returns its values."""
    values = struct.unpack_from('<' + layout, data, position)
    struct.pack_into('>' + layout, data, position, *values)
    return values


class Converter:
    def __init__(self, volume):
        self.volume = volume
        self.seen = set()

    def convert(self):
        values = swap(self.volume, 512 + 32, SUPER_BLOCK)
        self.block_size, self.shift = values[2], values[9]
        groups, blocks_per_group = values[10], values[8]
        root, indices = values[18:21], values[21:24]
        if indices != (0, 0, 0):
            raise ValueError('the volume has indices')

        bitmap = groups * blocks_per_group * self.block_size // 4
        swap(self.volume, self.block_size, '%dI' % bitmap)

        pending = [self.block(root)]
        while pending:
            block = pending.pop()
            if block not in self.seen:
                self.seen.add(block)
                pending += self.inode(block * self.block_size)

        # There, the superblock is at the very start.
        self.volume[:512] = self.volume[512:1024]
        self.volume[512:1024] = bytes(512)

    def block(self, run):
        return (run[0] << self.shift) + run[1]

    def inode(self, position):
        """Returns the blocks of the inodes this one refers to."""
        values = swap(self.volume, position, INODE)
        if values[0] != 0x3bbe0ad9:
            raise ValueError('no inode at %d' % position)
        mode, flags = values[6], values[7]
        attributes, size = values[13:16], values[17]
        swap(self.volume, position + 216, 'Q')

        item = position + INODE_SIZE
        while item <= position + size - 8:
            _, name_size, data_size = swap(self.volume, item, 'IHH')
            if name_size == 0:
                break
            item += 8 + name_size + 3 + data_size + 1

        found = [self.block(attributes)] if attributes != (0, 0, 0) else []
        if not stat.S_ISLNK(mode & 0o177777) or flags & LONG_SYMLINK:
            blocks = self.stream(position + 72)
            if stat.S_ISDIR(mode & 0o177777) or mode & 0o1000000000:
                found += self.directory(blocks)
        return found

    def runs(self, run):
        """The block_runs in the blocks of another one."""
        start = self.block(run) * self.block_size
        count = run[2] * self.block_size // 8
        values = swap(self.volume, start, RUN * count)
        runs = [values[i:i + 3] for i in range(0, len(values), 3)]
        return [run for run in runs if run[2] != 0]

    def stream(self, position):
        """Returns the numbers of the blocks with the data."""
        values = swap(self.volume, position, STREAM)
        runs = [values[i:i + 3] for i in range(0, 36, 3)]
        runs = [run for run in runs if run[2] != 0]
        indirect, double_indirect = values[37:40], values[41:44]
        if indirect[2] != 0:
            runs += self.runs(indirect)
        if double_indirect[2] != 0:
            for run in self.runs(double_indirect):
                runs += self.runs(run)
        return [self.block(run) + i for run in runs for i in range(run[2])]

    def directory(self, blocks):
        size = self.block_size
        data = bytearray()
        for block in blocks:
            data += self.volume[block * size:(block + 1) * size]

        found = []
        end = swap(data, 0, 'IIIIQQQ')[6]
        for node in range(NODE_SIZE, end, NODE_SIZE):
            _, _, overflow, count, length = swap(data, node, 'QQQHH')
            if overflow == FREE:
                continue
            lengths = node + (28 + length + 7) // 8 * 8
            swap(data, lengths, '%dH' % count)
            values = swap(data, lengths + 2 * count, '%dQ' % count)
            if overflow == NONE:
                found += values

        for i, block in enumerate(blocks):
            self.volume[block * size:(block + 1) * size] \
                = data[i * size:(i + 1) * size]
        return found


def to_big_endian(volume):
    """volume is a bytearray with the whole volume."""
    Converter(volume).convert()
