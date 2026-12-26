"""Stage a private preview from an already tested Android ZIP and DroidDeck pair."""
import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo


LIB = "libvulkan_panfrost.so"
ICD = "panfrost_icd.aarch64.json"
ROOT = Path(__file__).resolve().parents[1]


def encoded(obj):
    return (json.dumps(obj, indent=2) + "\n").encode()


def digest(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_zip(path, expected):
    with ZipFile(path) as archive:
        require(sorted(archive.namelist()) == sorted(expected), f"Unexpected contents in {path}")
        return {name: archive.read(name) for name in expected}


def write_zip(path, files):
    with ZipFile(path, "x") as archive:
        for name, data in files.items():
            info = ZipInfo(name)
            info.create_system = 3
            info.external_attr = 0o100644 << 16
            archive.writestr(info, data, compress_type=ZIP_DEFLATED)
    require(read_zip(path, files) == files, f"Verification failed for {path}")


def stage(android, pair, out, number):
    require(number > 0, "Expected a positive preview number")
    base = ["meta.json", LIB, "NOTICE.txt"]
    contents = ["manifest.json"] + ["android/" + k for k in base] + ["linux/" + k for k in base + [ICD]]
    single = read_zip(android, base)
    bundle = read_zip(pair, contents)
    require(single[LIB] == bundle["android/" + LIB], "Android libraries differ")
    require(single["NOTICE.txt"] == bundle["android/NOTICE.txt"] == bundle["linux/NOTICE.txt"],
            "Notices differ")
    manifest = json.loads(bundle["manifest.json"])
    require(manifest["drivers"] == {abi: {"path": abi} for abi in ("android", "linux")},
            "Unexpected driver layout")
    meta = json.loads(single["meta.json"])
    linux = json.loads(bundle["linux/meta.json"])
    icd = json.loads(bundle["linux/" + ICD])["ICD"]
    require(meta["libraryName"] == linux["libraryName"] == LIB and icd["library_path"] == "./" + LIB,
            "Incorrect library path")
    require(linux["driverVersion"] == "Vulkan " + icd["api_version"], "ICD version mismatch")
    revisions = []
    hashes = {}
    for abi in ("android", "linux"):
        data = bundle[abi + "/" + LIB]
        require(data[:6] == b"\x7fELF\x02\x01" and data[18:20] == b"\xb7\0", "Expected AArch64")
        ids = set(re.findall(rb"\(git-([0-9a-f]{10,40})\)", data))
        require(len(ids) == 1, "Missing or ambiguous embedded revision")
        revisions.append(ids.pop().decode())
        hashes[abi] = digest(data)
    require(revisions[0] == revisions[1], "Driver revisions differ")
    commit = subprocess.check_output(["git", "-C", str(ROOT), "rev-parse", "--verify",
                                      revisions[0] + "^{commit}"], text=True).strip()
    version = f"0.1.0-preview.{number}"
    tag = f"PanVK-Mali-G2-Preview{number}"
    name = f"PanVK Mali-G2 Preview {number} ({commit[:7]})"
    meta.update(name=name, driverVersion=linux["driverVersion"],
                description="Mali-G2-Ultra-NX v15 preview for Armv8.6-A Android with kbase.")
    linux.update(name=name + " Linux",
                 description="Mali-G2-Ultra-NX v15 preview for Armv8.6-A Linux with kbase.")
    manifest.update(package=name, version=version, tag=tag)
    single["meta.json"] = bundle["android/meta.json"] = encoded(meta)
    bundle["linux/meta.json"] = encoded(linux)
    bundle["manifest.json"] = encoded(manifest)

    out.mkdir(parents=True, exist_ok=False)
    write_zip(out / f"{tag}-Android.zip", single)
    write_zip(out / f"{tag}-Pair.zip", bundle)
    (out / "source.json").write_bytes(encoded(dict(version=version, commit=commit, libraries=hashes)))
    sums = "".join(f"{digest(p.read_bytes())}  {p.name}\n" for p in sorted(out.iterdir()))
    (out / "SHA256SUMS").write_bytes(sums.encode())
    print(sums, end="")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("android", type=Path)
    parser.add_argument("pair", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--number", type=int, required=True)
    args = parser.parse_args()
    stage(args.android, args.pair, args.out, args.number)
