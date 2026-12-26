"""Check indexed, padded and instanced draws against full RGBA8 output."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runner", type=Path)
    parser.add_argument("driver", type=Path)
    args = parser.parse_args()
    src = Path(__file__).resolve().parents[1] / "fixtures"
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        for shader in ("fsrun_mesh.vert", "triangle.frag"):
            subprocess.run(["glslangValidator", "-V", src / shader, "-o", d / shader], check=True)
        command = [args.runner.resolve(), args.driver.resolve(), "triangle.frag", "32", "16", "1", "37"]
        env = {k: v for k, v in os.environ.items() if not k.startswith("FSRUN_")}
        env.update(FSRUN_VS="fsrun_mesh.vert", FSRUN_INSTANCES="2", FSRUN_VERTEX_COMPONENTS="2",
                   FSRUN_VERTICES="4", FSRUN_VERTEX_FILE="vb", FSRUN_DUMP="result")
        quad = [struct.pack("<2f", x, y) for x, y in ((-1, -1), (0, -1), (-1, 1), (0, 1))]
        order = (0, 1, 2, 2, 1, 3)
        (d / "vb").write_bytes(b"".join(quad))
        (d / "padded").write_bytes(b"".join(v + bytes(56) for v in quad))
        (d / "expanded").write_bytes(b"".join(quad[i] for i in order))
        (d / "large").write_bytes(bytes(65536 * 8) + (d / "vb").read_bytes())
        (d / "u16").write_bytes(struct.pack("<6H", *order))
        (d / "u32").write_bytes(struct.pack("<6I", *(65536 + i for i in order)))
        (d / "bad").write_bytes(struct.pack("<3H", 0, 1, 4))
        (d / "short").write_bytes(bytes(5))

        def check(status=0, *, blank=0, **options):
            settings = {**env, **{"FSRUN_" + k: str(v) for k, v in options.items()}}
            (d / "result").unlink(missing_ok=True)
            r = subprocess.run(command, env=settings, cwd=d, capture_output=True, timeout=30)
            if r.returncode != status:
                raise RuntimeError((options, r.returncode, r.stderr[-400:]))
            row = bytes(blank * 4) + bytes((255, 0, 255, 255)) * (32 - blank)
            if status == 0 and (d / "result").read_bytes() != row * 16:
                raise RuntimeError(f"Wrong pixels for {options}")

        check(VERTICES=6, VERTEX_FILE="expanded")
        check(INDEX16="u16")
        check(INDEX16="u16", VERTEX_FILE="padded", VERTEX_STRIDE=64)
        check(INDEX32="u32", VERTICES=65540, VERTEX_FILE="large")
        check(2, INDEX16="u16", INDEX32="u32")
        check(2, INDEX16="bad")
        check(2, INDEX16="short")
        check(2, INDEX32="u32")
        check(2, VERTEX_STRIDE=4)
        check(2, VERTEX_STRIDE=9)
        check(2, INSTANCES=0)
        depth = dict(INDEX16="u16", DEPTH=1)
        check(**depth, DSCLEAR=1, blank=16)
        check(**depth, DSCLEAR=2)
        check(**depth, DSCLEAR=1, DEPTH_REVERSE=1, DSCLEAR_DEPTH=0.3)
        check(**depth, DSCLEAR=1, DEPTH_REVERSE=1, DSCLEAR_DEPTH=0.75, DSCLEAR_WIDTH=28, blank=28)
        check(**depth, DSCLEAR=2, DEPTH_REVERSE=1, DSCLEAR_DEPTH=0.75, DSCLEAR_WIDTH=28)
        check(2, **depth, DEPTH_REVERSE=2)
        check(2, **depth, DSCLEAR_WIDTH=3)
        for width in ("", "2x", 0, 33):
            check(2, **depth, DSCLEAR=1, DSCLEAR_WIDTH=width)
        for z in ("", "nan", "0.1x", -1, 1.1):
            check(2, **depth, DSCLEAR=1, DSCLEAR_DEPTH=z)
        print("Mesh draw checks passed")


if __name__ == "__main__":
    main()
