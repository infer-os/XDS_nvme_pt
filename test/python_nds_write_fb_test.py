#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run the NDS write fallback against a scratch filesystem on a physical A2."""
import argparse
import ctypes as ct
import os
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

import nds


def checked(name, value, expected=0):
    if value != expected:
        raise RuntimeError(f"{name}: expected {expected}, got {value}")


def load_acl():
    path = os.environ.get("NDS_LIB_ENV_ASCEND_ACL_LIB") or "libascendcl.so"
    acl = ct.CDLL(path)
    for name, args in {
        "aclInit": [ct.c_char_p],
        "aclFinalize": [],
        "aclrtSetDevice": [ct.c_int32],
        "aclrtResetDevice": [ct.c_int32],
        "aclrtMalloc": [ct.POINTER(ct.c_void_p), ct.c_size_t, ct.c_int],
        "aclrtFree": [ct.c_void_p],
        "aclrtMemcpy": [ct.c_void_p, ct.c_size_t, ct.c_void_p, ct.c_size_t, ct.c_int],
    }.items():
        getattr(acl, name).argtypes = args
        getattr(acl, name).restype = ct.c_int
    return acl


def run(args, path, cleanup):
    acl = load_acl()
    checked("aclInit", acl.aclInit(None))
    cleanup.callback(lambda: checked("aclFinalize", acl.aclFinalize()))
    checked("aclrtSetDevice", acl.aclrtSetDevice(args.device))
    cleanup.callback(lambda: checked("aclrtResetDevice", acl.aclrtResetDevice(args.device)))

    hbm = ct.c_void_p()
    checked("aclrtMalloc", acl.aclrtMalloc(ct.byref(hbm), args.bytes, 3))
    cleanup.callback(lambda: checked("aclrtFree", acl.aclrtFree(hbm)))
    block = bytes(range(256)) * 16
    pattern = bytearray(block * (args.bytes // 4096))
    for offset in range(0, args.bytes, 4096):
        pattern[offset:offset + 4] = (offset // 4096).to_bytes(4, "little")
    payload = (ct.c_char * args.bytes).from_buffer(pattern)
    checked("copy pattern to HBM",
            acl.aclrtMemcpy(hbm, args.bytes, payload, args.bytes, 1))

    fd = os.open(path, os.O_RDWR | os.O_DIRECT | os.O_CLOEXEC)
    cleanup.callback(os.close, fd)
    checked("nds.init", nds.init())
    cleanup.callback(lambda: checked("nds.exit", nds.exit()))
    if not args.write_only:
        checked("nds.register_fs", nds.register_fs([fd]))
        cleanup.callback(lambda: checked("nds.unregister_fs", nds.unregister_fs([fd])))
    ctx = nds.io_new_ctx(1)
    if isinstance(ctx, int):
        raise RuntimeError(f"nds.io_new_ctx: {ctx}")
    cleanup.callback(lambda: checked("nds.io_destroy_ctx", nds.io_destroy_ctx(ctx)))

    # Cross chunk boundaries and check byte order across two source ranges.
    split = 132 * 1024
    write_iov = [(hbm.value, split), (hbm.value + split, args.bytes - split)]
    for i in range(args.iterations):
        start = time.monotonic()
        checked("submit write", nds.io_submit(ctx, [
            (nds.NDS_IO_OP_PWRITE, fd, 0, write_iov, 0, 0, 1),
        ]), 1)
        checked("write completion", nds.io_getevents(ctx, 1, 1, args.timeout),
                [(1, args.bytes)])
        elapsed = time.monotonic() - start
        print(f"write {i + 1}: {args.bytes / elapsed / 1e9:.3f} GB/s "
              f"({args.bytes} bytes in {elapsed:.6f} s)", flush=True)

    with open(path, "rb") as handle:
        if handle.read() != pattern:
            raise RuntimeError("POSIX readback differs from the HBM pattern")
    if args.write_only:
        return

    iov = [(hbm.value, args.bytes)]
    # Replace HBM data first so a read that writes nothing cannot pass.
    zeroes = ct.create_string_buffer(args.bytes)
    checked("clear HBM", acl.aclrtMemcpy(hbm, args.bytes, zeroes, args.bytes, 1))
    checked("submit raw P2P read", nds.io_submit(ctx, [
        (nds.NDS_IO_OP_PREAD, fd, 0, iov, 0, 0, 2),
    ]), 1)
    checked("read completion", nds.io_getevents(ctx, 1, 1, args.timeout),
            [(2, args.bytes)])
    readback = bytearray(args.bytes)
    dest = (ct.c_char * args.bytes).from_buffer(readback)
    checked("copy P2P result from HBM",
            acl.aclrtMemcpy(dest, args.bytes, hbm, args.bytes, 2))
    if readback != pattern:
        raise RuntimeError("P2P readback differs from the HBM pattern")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scratch_dir", type=Path)
    parser.add_argument("--device", type=int, default=0)
    parser.add_argument("--bytes", type=int, default=4 << 20)
    parser.add_argument("--iterations", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--write-only", action="store_true",
                        help="skip the topology registration and P2P readback")
    args = parser.parse_args()
    if not 132 * 1024 < args.bytes < 1 << 32 or args.bytes % 4096:
        parser.error("--bytes must be a multiple of 4096 between 132 KiB and 4 GiB")
    if args.iterations < 1 or args.timeout <= 0:
        parser.error("--iterations and --timeout must be positive")
    d2h = os.environ.get("NDS_LIB_ENV_WRITE_FB_D2H", "thread")
    if d2h != "thread":
        parser.error("physical NPU test requires NDS_LIB_ENV_WRITE_FB_D2H=thread")

    with tempfile.TemporaryDirectory(prefix="nds-write-fb-", dir=args.scratch_dir) as tmp:
        path = Path(tmp) / "payload"
        path.touch(exist_ok=False)
        with ExitStack() as cleanup:
            run(args, path, cleanup)
    print("POSIX and P2P readback passed" if not args.write_only else "POSIX readback passed")


if __name__ == "__main__":
    main()
