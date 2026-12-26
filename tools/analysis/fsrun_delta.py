"""Make or apply a verified binary delta for a local fsrun driver copy."""

import argparse
import struct
import tempfile
import zlib
from hashlib import sha256
from pathlib import Path


# exp541c format: base and result SHA-256 digests, then u16le-sized zlib streams.
BLOCK = 16384


def dictionary(base, offset):
    return base[max(0, offset - 4096):offset + BLOCK + 4096]


def make(base, new, out):
    digest = sha256(new).digest()
    out.write(sha256(base).digest() + digest)
    for offset in range(0, len(new), BLOCK):
        obj = zlib.compressobj(level=5, zdict=dictionary(base, offset))
        data = obj.compress(new[offset:offset + BLOCK]) + obj.flush()
        out.write(struct.pack("<H", len(data)))
        out.write(data)
    return digest


def apply(base, delta, out):
    if len(delta) < 64:
        raise ValueError("truncated delta header")
    if sha256(base).digest() != delta[:32]:
        raise ValueError("base SHA-256 mismatch")
    result = sha256()
    pos = 64
    while pos < len(delta):
        if pos + 2 > len(delta):
            raise ValueError("truncated block length")
        size, = struct.unpack_from("<H", delta, pos)
        pos += 2
        if not size or pos + size > len(delta):
            raise ValueError("invalid block length")
        obj = zlib.decompressobj(zdict=dictionary(base, out.tell()))
        block = obj.decompress(delta[pos:pos + size], BLOCK + 1)
        pos += size
        if not obj.eof or obj.unused_data or not 0 < len(block) <= BLOCK:
            raise ValueError("invalid compressed block")
        if len(block) != BLOCK and pos != len(delta):
            raise ValueError("short non-final block")
        result.update(block)
        out.write(block)
    if result.digest() != delta[32:64]:
        raise ValueError("result SHA-256 mismatch")
    return result.digest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    for fn, src, dst in ((make, "NEW", "DELTA"), (apply, "DELTA", "NEW")):
        command = commands.add_parser(fn.__name__)
        command.set_defaults(run=fn)
        command.add_argument("base", type=Path, metavar="BASE")
        command.add_argument("src", type=Path, metavar=src)
        command.add_argument("dst", type=Path, metavar=dst)
    args = parser.parse_args()
    try:
        if args.dst.exists() and (args.dst.samefile(args.base) or args.dst.samefile(args.src)):
            raise ValueError("output would overwrite an input")
        out = tempfile.NamedTemporaryFile(dir=args.dst.parent, delete=False)
        tmp = Path(out.name)
        try:
            with out:
                digest = args.run(args.base.read_bytes(), args.src.read_bytes(), out)
            tmp.replace(args.dst)
        finally:
            tmp.unlink(missing_ok=True)
    except (OSError, ValueError, zlib.error) as exc:
        parser.error(str(exc))
    print(digest.hex())


if __name__ == "__main__":
    main()
