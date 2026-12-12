#!/usr/bin/env python3
import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import errno
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import time

from snapshots import MiB, expect_errno, inner_mount, mounted, snapshot_command, snapshot_image


PASSWORD='test phrase žluťoučký'.encode()
CHANGED='other test phrase 中文'.encode()
SAVED='state před převodem 中文'
DELETED='deleted state před převodem'
DATA=(b'known plaintext disk sector!'*157)[:4096]
RELEASED=(b'discarded sensitive sector!'*158)[:4096]


# Drive the same foreground CLI used for interactive conversion and inspection.
def invoke(binary, *arguments, password=None, check=True):
    command=[binary, *map(str, arguments)]
    if password is not None:
        command+=['--password-fd', '0']
    return subprocess.run(command, input=None if password is None else password+b'\n',
                          stdin=subprocess.DEVNULL if password is None else None,
                          capture_output=True, check=check, timeout=30)


# Wait for durable progress while the mounted disk remains available.
def progress(mount, mode, moving=False):
    deadline=time.monotonic()+30
    while time.monotonic()<deadline:
        stats=json.loads((mount/'stats').read_text())
        assert 'conversionError' not in stats, stats
        if stats['encryption']==mode and (not moving or 0<stats['conversionPercent']<100):
            return stats
        time.sleep(.005)
    raise AssertionError((mode, stats))


# Search only the test store, including retained journal tails and reusable slots.
def raw_contains(store, needle):
    return any(needle in path.read_bytes() for path in store.parent.glob(store.name+'*') if path.is_file()) or any(
        needle in path.read_bytes() for path in store.parent.glob(store.name+'.snapshots/*.snap'))


# Test live conversion, immutable sharing, resumption, rewrapping and real plaintext removal.
def check_conversion(binary, root, backing, peer):
    store, mount=backing/'changes', root/'mounted'
    size=32*MiB
    content=DATA*(size//4096)
    with mounted(peer or binary, store, mount, size=48) as image:
        with image.open('r+b', buffering=0) as disk:
            assert os.pwrite(disk.fileno(), content, 0)==size
            assert os.pwrite(disk.fileno(), RELEASED, size)==4096
            snapshot_command(mount, 'create '+DELETED)
            assert os.pwrite(disk.fileno(), DATA, size)==4096
            snapshot_command(mount, 'create '+SAVED)
            snapshot_command(mount, 'delete '+DELETED)
    assert store.read_bytes().startswith(b'DYNFS600') and raw_contains(store, RELEASED)
    with mounted(binary, store, mount, interrupt=True) as image:
        saved=snapshot_image(mount, SAVED)
        with image.open('r+b', buffering=0) as disk, saved.open('rb', buffering=0) as view:
            invoke(binary, '--encrypt', mount, password=PASSWORD)
            progress(mount, 'encrypting', moving=True)
            assert os.pread(view.fileno(), 4096, size)==DATA
            assert os.pread(disk.fileno(), 10, 0)==DATA[:10]
            assert os.pwrite(disk.fileno(), b'working', 4094)==7
            os.fsync(disk.fileno())
    with mounted(binary, store, mount, password=PASSWORD) as image:
        stats=progress(mount, 'encrypted')
        assert stats['conversionPercent']==100 and stats['version']==602
        saved=snapshot_image(mount, SAVED)
        with image.open('rb', buffering=0) as disk, saved.open('rb', buffering=0) as view:
            assert os.pread(disk.fileno(), 7, 4094)==b'working'
            assert os.pread(view.fileno(), 8192, 0)==DATA*2
        for needle in (DATA[:48], RELEASED[:48], SAVED.encode(), DELETED.encode()):
            assert not raw_contains(store, needle), needle
        header=Path(str(store)+'.crypt.key').read_bytes()
        assert invoke(binary, '--change-password', mount, password=CHANGED, check=False).returncode
        assert invoke(binary, '--change-password', mount, password=CHANGED+b'\n'+PASSWORD, check=False).returncode
        # The mounted daemon also rejects obsolete or unauthenticated direct control writes.
        with (mount/'encryption').open('wb', buffering=0) as control:
            for frame in (b'D', b'P'+CHANGED, b'P'+PASSWORD+b'\0', b'P'+PASSWORD+b'\0'+CHANGED+b'\0'):
                expect_errno(lambda: os.pwrite(control.fileno(), frame, 0), errno.EINVAL)
            expect_errno(lambda: os.pwrite(control.fileno(), b'D'+CHANGED, 0), errno.EACCES)
        assert Path(str(store)+'.crypt.key').read_bytes()==header
        invoke(binary, '--change-password', mount, password=PASSWORD+b'\n'+CHANGED)
        assert invoke(binary, '--decrypt', mount, password=PASSWORD, check=False).returncode
    assert invoke(binary, '-f', store, '--info', check=False).returncode
    assert invoke(binary, '-f', store, '--info', password=PASSWORD, check=False).returncode
    if peer:
        assert invoke(peer, '-f', store, '--info', check=False).returncode
    catalog=invoke(binary, '-f', store, '--snapshots', '--json', password=CHANGED)
    assert {SAVED, DELETED}<={point['name'] for point in json.loads(catalog.stdout)['snapshots']}
    with mounted(binary, store, mount, password=CHANGED, interrupt=True) as image:
        invoke(binary, '--decrypt', mount, password=CHANGED)
        progress(mount, 'decrypting', moving=True)
        with image.open('r+b', buffering=0) as disk:
            assert os.pread(disk.fileno(), 7, 4094)==b'working'
            assert os.pwrite(disk.fileno(), b'plain again', size+4096)==11
            os.fsync(disk.fileno())
    assert invoke(binary, '-f', store, '--info', check=False).returncode
    with mounted(binary, store, mount, password=CHANGED):
        assert progress(mount, 'plain')['conversionPercent']==100
    assert not list(backing.glob(store.name+'.crypt.*')) and not list(backing.glob(store.name+'.*.tags'))
    assert raw_contains(store, SAVED.encode()) and raw_contains(store, DATA[:48])
    assert not raw_contains(store, RELEASED[:48])
    with mounted(peer or binary, store, mount) as image:
        with image.open('rb', buffering=0) as disk:
            assert os.pread(disk.fileno(), 11, size+4096)==b'plain again'
        with snapshot_image(mount, SAVED).open('rb', buffering=0) as saved:
            assert os.pread(saved.fileno(), MiB, size-MiB)==content[:MiB]


# Require a real passphrase from the first activation and reject altered blocks.
def check_integrity(binary, root, backing):
    store, mount=backing/'integrity', root/'integrity-mount'
    with mounted(binary, store, mount, size=4) as image:
        before=store.read_bytes()
        assert invoke(binary, '--encrypt', mount, password=b'', check=False).returncode
        assert store.read_bytes()==before and not list(backing.glob(store.name+'.crypt.*'))
        assert progress(mount, 'plain')['version']==600
        invoke(binary, '--encrypt', mount, password=PASSWORD)
        progress(mount, 'encrypted')
        key=Path(str(store)+'.crypt.key')
        header=key.read_bytes()
        assert invoke(binary, '--change-password', mount, password=b'', check=False).returncode
        assert key.read_bytes()==header
        with image.open('r+b', buffering=0) as disk:
            assert os.pwrite(disk.fileno(), DATA, 0)==4096
            os.fsync(disk.fileno())
    assert not raw_contains(store, DATA[:48]) and not raw_contains(store, PASSWORD)
    # A real background mount redirects stdin after the passphrase has been read.
    invoke(binary, '-f', store, '-m', mount, password=PASSWORD)
    try:
        with (mount/'virtual.dat').open('rb', buffering=0) as disk:
            assert os.pread(disk.fileno(), len(DATA), 0)==DATA
    finally:
        subprocess.run(['umount', mount], check=True)
    for _ in range(300):
        if not Path(str(store)+'.lock').exists():
            break
        time.sleep(.01)
    assert invoke(binary, '-f', store, '--info', password=b'', check=False).returncode
    with Path(str(store)+'.0').open('r+b', buffering=0) as part:
        byte=part.read(1)
        assert os.pwrite(part.fileno(), bytes([byte[0]^1]), 0)==1
        os.fsync(part.fileno())
    with mounted(binary, store, mount, password=PASSWORD) as image:
        with image.open('rb', buffering=0) as disk:
            expect_errno(lambda: os.pread(disk.fileno(), 4096, 0), errno.EBADMSG)


# Exercise odd runs, concurrent writers and tag file eviction, then verify every byte after remount.
def check_parallel(binary, root, backing):
    store, mount=backing/'parallel', root/'parallel-mount'
    chunks=[(i*20*MiB, os.urandom(16*MiB+4096)) for i in range(4)]
    with ExitStack() as stack:
        # A cache must leave enough descriptors to grow a split store and publish a checkpoint.
        original=resource.getrlimit(resource.RLIMIT_NOFILE)
        limit=40 if original[0]==resource.RLIM_INFINITY else min(40, original[0])
        resource.setrlimit(resource.RLIMIT_NOFILE, (limit, original[1]))
        stack.callback(resource.setrlimit, resource.RLIMIT_NOFILE, original)
        image=stack.enter_context(mounted(binary, store, mount, size=80))
        invoke(binary, '--encrypt', mount, password=PASSWORD)
        progress(mount, 'encrypted')
        with image.open('r+b', buffering=0) as disk, ThreadPoolExecutor(4) as writers:
            requests=[writers.submit(os.pwrite, disk.fileno(), data, offset) for offset, data in chunks]
            assert all(request.result(timeout=30)==len(data) for request, (_, data) in zip(requests, chunks))
            os.fsync(disk.fileno())
        assert len(list(backing.glob(store.name+'.*.tags')))>16
    with mounted(binary, store, mount, password=PASSWORD) as image, image.open('rb', buffering=0) as disk:
        for offset, data in chunks:
            assert os.pread(disk.fileno(), len(data), offset)==data


if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('binary')
    parser.add_argument('--peer', help='Previous format-600 executable')
    parser.add_argument('--fat32', action='store_true')
    args=parser.parse_args()
    binary=str(Path(args.binary).resolve())
    peer=str(Path(args.peer).resolve()) if args.peer else None
    with tempfile.TemporaryDirectory(prefix='dynfilefs-encryption-') as folder:
        root=Path(folder)
        if args.fat32:
            image=root/'fat.img'
            with image.open('xb') as fd:
                fd.truncate(256*MiB)
            subprocess.run(['mkfs.fat', '-F32', str(image)], check=True, capture_output=True)
            with inner_mount(image, root/'fat', 'vfat') as backing:
                check_conversion(binary, root, backing, peer)
                check_integrity(binary, root, backing)
                check_parallel(binary, root, backing)
        else:
            check_conversion(binary, root, root, peer)
            check_integrity(binary, root, root)
            check_parallel(binary, root, root)
    print('PASS: live encryption, interruption in both directions, password change and authentic plaintext round trip')
