#!/usr/bin/env python3
# Copyright 2026, the bfs-macos authors.
# SPDX-License-Identifier: MIT
"""Reads randomly damaged copies of a volume with objects/walk.

usage: fuzz.py <walk> <volume> <directory for failures> [<count> [<jobs>]]

Damaged volumes may give errors, but should neither crash nor hang.
"""

import collections
import concurrent.futures
import os
import random
import re
import subprocess
import sys

TIMEOUT = 60


def attempt(walk, volume, blocks, directory, seed):
    chance = random.Random(seed)
    data = bytearray(volume)
    for _ in range(chance.choice((1, 2, 5, 20))):
        block = 0 if chance.random() < 0.05 else chance.choice(blocks)
        # Most of what matters is at the start of a block.
        position = block * 1024 + chance.choice(
            (chance.randrange(1024), chance.randrange(256)))
        length = chance.choice((1, 2, 4, 8))
        value = chance.choice((chance.randbytes(length), b'\xff' * length,
                               bytes(length)))
        data[position:position + length] = value

    path = '%s/%d.img' % (directory, seed)
    with open(path, 'wb') as file:
        file.write(data)
    try:
        result = subprocess.run([walk, path], capture_output=True,
                                timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return seed, 'timeout'
    output = result.stderr.decode(errors='replace')
    found = re.search(r'SUMMARY: AddressSanitizer.*', output) \
        or re.search(r'\S+: runtime error: .*', output)
    if result.returncode == 0 and not found:
        os.unlink(path)
        return seed, 'clean' if ' 0 errors' in output else 'errors reported'
    if found:
        return seed, re.sub(r'0x[0-9a-f]+|\d{5,}', 'N', found.group(0))
    return seed, 'exit code %d: %s' % (result.returncode, output[-200:])


def main():
    walk, volume, directory = sys.argv[1:4]
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 500
    jobs = int(sys.argv[5]) if len(sys.argv) > 5 else 4
    with open(volume, 'rb') as file:
        data = file.read()
    blocks = [i for i in range(len(data) // 1024)
              if any(data[i * 1024:(i + 1) * 1024])]
    os.makedirs(directory, exist_ok=True)

    results = collections.defaultdict(list)
    with concurrent.futures.ThreadPoolExecutor(jobs) as executor:
        for seed, result in executor.map(
                lambda seed: attempt(walk, data, blocks, directory, seed),
                range(count)):
            results[result].append(seed)
    for result, seeds in sorted(results.items(), key=lambda r: -len(r[1])):
        print('%5d  %s  (such as %d)' % (len(seeds), result, seeds[0]))
    return any(result not in ('clean', 'errors reported')
               for result in results)


if __name__ == '__main__':
    sys.exit(main())
