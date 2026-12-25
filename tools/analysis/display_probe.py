"""Check DroidDeck display buffer compatibility without presenting a frame.

Usage: python3 display_probe.py SOCKET [LOADER --library-path LIBS] PROBE DRIVER
Run as the session user against the live compositor. Only the fresh RGBA8
buffers are passed to vulkan_display_probe, as its standard input fd.
"""
import array
import fcntl
import mmap
import os
import socket
import struct
import subprocess
import sys

MAGIC = 0x42444444
REQUEST = struct.Struct("<8I3Q")
REPLY = struct.Struct("<IIQQ")
SIZE = 5120 * 720
DMA_BUF_IOCTL_SYNC = 0x40086200  # Linux arm64, uint64_t
READ, END = 1, 4


def check_pixels(fd):
    with mmap.mmap(fd, SIZE, flags=mmap.MAP_SHARED, prot=mmap.PROT_READ) as pixels:
        fcntl.ioctl(fd, DMA_BUF_IOCTL_SYNC, struct.pack("Q", READ))
        try:
            if pixels[:] != bytes([255, 0, 0, 255]) * (SIZE // 4):
                raise ValueError("GPU clear did not produce opaque red throughout the buffer")
        finally:
            fcntl.ioctl(fd, DMA_BUF_IOCTL_SYNC, struct.pack("Q", READ | END))


def probe(conn, fmt, command):
    conn.sendall(REQUEST.pack(MAGIC, 1, 1, 1280, 720, int.from_bytes(fmt, "little"),
                              5120, 0, SIZE, 0, 0))
    fds = array.array("i")
    reply, controls, flags, _ = conn.recvmsg(
        REPLY.size, socket.CMSG_SPACE(fds.itemsize), socket.MSG_CMSG_CLOEXEC)
    try:
        for level, kind, raw in controls:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                fds.frombytes(raw)
        magic, status, ident, size = REPLY.unpack(reply)
        if magic != MAGIC or flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC):
            raise ValueError("invalid display buffer reply")
        print(fmt.decode(), "status", status, "bytes", size, flush=True)
        if status:
            if fds:
                raise ValueError("unexpected fd with failed allocation")
            return False
        if not ident or len(fds) != 1 or size != os.lseek(fds[0], 0, os.SEEK_END) or size < SIZE:
            raise ValueError("invalid display buffer")
        os.lseek(fds[0], 0, os.SEEK_SET)
        if fmt in (b"XB24", b"AB24"):
            subprocess.run(command, stdin=fds[0], check=True, timeout=10)
            check_pixels(fds[0])
            print("921600 RGBA pixels OK", flush=True)
        conn.sendall(REQUEST.pack(MAGIC, 1, 2, 0, 0, 0, 0, 0, 0, ident, 0))
        return True
    finally:
        for fd in fds:
            os.close(fd)


def main(path, command):
    if not os.getuid():
        raise PermissionError("run as the DroidDeck session user")
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
        conn.settimeout(2)
        conn.connect(path)
        _, uid, _ = struct.unpack("3i", conn.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
        if uid != os.getuid():
            raise PermissionError("compositor belongs to a different user")
        accepted = [fmt for fmt in (b"XR24", b"AR24", b"XB24", b"AB24") if probe(conn, fmt, command)]
        if not {b"XB24", b"AB24"}.issubset(accepted):
            raise RuntimeError("could not verify both linear RGBA display formats")


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:])
