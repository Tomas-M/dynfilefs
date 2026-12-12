#!/usr/bin/env python3
import argparse
from contextlib import ExitStack
import json
import math
import mmap
import os
from pathlib import Path
import random
from statistics import median
import subprocess
import tempfile
import time

from run import mounted

MIB=1024*1024


# Wait for an empty fixture to finish activation before charging any time to a write.
def activate(binary, mount):
    password=os.urandom(24).hex().encode()
    subprocess.run([binary, '--encrypt', str(mount), '--password-fd', '0'], input=password+b'\n',
                   check=True, capture_output=True, timeout=30)
    deadline=time.monotonic()+30
    while time.monotonic()<deadline:
        stats=json.loads((mount/'stats').read_bytes())
        if 'conversionError' in stats: raise RuntimeError(stats['conversionError'])
        if stats['encryption']=='encrypted': return
        time.sleep(.01)
    raise TimeoutError('Encryption activation did not finish')


# Rotate the cases on one backing filesystem, including for individual synchronous writes.
def trial(cases, parent, data, mib, samples, repeat):
    with tempfile.TemporaryDirectory(prefix='dynfilefs-write-', dir=parent) as scratch, ExitStack() as stack:
        fds={}
        for case, binary in cases:
            root=Path(scratch)/case
            root.mkdir()
            image, _=stack.enter_context(mounted(binary, root, part_size=512))
            if case!='plain': activate(binary, image.parent)
            fd=os.open(image, os.O_RDWR|os.O_DIRECT)
            stack.callback(os.close, fd)
            fds[case]=fd
        results={case:{} for case in fds}
        order=list(fds)
        for case in order[repeat%len(order):]+order[:repeat%len(order)]:
            fd=fds[case]
            start=time.perf_counter_ns()
            for block in range(mib):
                if os.pwrite(fd, data[block*MIB:(block+1)*MIB], block*MIB)!=MIB:
                    raise OSError('Short sequential benchmark write')
            written=time.perf_counter_ns()
            os.fsync(fd)
            end=time.perf_counter_ns()
            results[case]={'seq_mib_s':mib*1e9/(end-start), 'seq_write_ms':(written-start)/1e6,
                           'seq_fsync_ms':(end-written)/1e6}
        rng=random.Random(437+repeat)
        with data[:4096] as small:
            for synced in (False, True):
                timings={case:[] for case in fds}
                for block in rng.sample(range(mib*256), samples):
                    rng.shuffle(order)
                    for case in order:
                        start=time.perf_counter_ns()
                        if os.pwrite(fds[case], small, block*4096)!=4096:
                            raise OSError('Short random benchmark write')
                        if synced: os.fsync(fds[case])
                        timings[case].append((time.perf_counter_ns()-start)/1e6)
                for case, values in timings.items():
                    os.fsync(fds[case])
                    results[case]['sync4k_p95_ms' if synced else 'write4k_p95_ms']=sorted(values)[math.ceil(samples*.95)-1]
        return results


if __name__=='__main__':
    parser=argparse.ArgumentParser(description='Measure direct writes to disposable plain and encrypted FUSE stores')
    parser.add_argument('binary', type=Path)
    parser.add_argument('--previous', type=Path, help='Also measure this binary with encryption enabled')
    parser.add_argument('--directory', required=True, type=Path, help='Existing backing filesystem to measure')
    parser.add_argument('--mib', type=int, default=128)
    parser.add_argument('--samples', type=int, default=128, help='Random writes per case and sync policy in each trial')
    parser.add_argument('--repeats', type=int, default=3)
    args=parser.parse_args()
    if not (1<=args.mib<=512 and 1<=args.samples<=args.mib*256 and args.repeats>0):
        parser.error('Invalid fixture size, sample count or repeat count')
    cases=[('plain', str(args.binary.resolve())), ('encrypted', str(args.binary.resolve()))]
    if args.previous: cases.append(('previous', str(args.previous.resolve())))
    rows=[]
    with mmap.mmap(-1, args.mib*MIB) as buffer, memoryview(buffer) as data:
        for block in range(args.mib):
            data[block*MIB:(block+1)*MIB]=os.urandom(MIB)
        for i in range(args.repeats):
            rows.append(trial(cases, args.directory, data, args.mib, args.samples, i))
            print(json.dumps({'trial':i+1, 'cases':rows[-1]}), flush=True)
    for case, _ in cases:
        print(json.dumps({'case':case, 'median':{key:median(row[case][key] for row in rows) for key in rows[0][case]}}))
