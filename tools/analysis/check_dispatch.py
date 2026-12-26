"""Exercise v15 dispatch, local storage and compute spill handling in a native Mesa build."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


def build_test(build, exe, unit):
    entries = json.loads((build / "compile_commands.json").read_text())
    if unit == "bifrost":
        entry = next(e for e in entries if e["file"].endswith("/bifrost_compile.c"))
        libs = ["panfrost/compiler/bifrost/libpanfrost_bifrost.a", "util/libmesa_util.a",
                "compiler/nir/libnir.a", "compiler/libcompiler.a"]
    elif unit in ("shader", "nir"):
        if unit == "nir":
            entry = next(e for e in entries if e["file"].endswith("/bifrost_nir.c"))
        else:
            entry = next(e for e in entries
                         if "libpanvk_v15.a.p/panvk_vX_shader.c.o" in e["command"])
        libs = ["compiler/nir/libnir.a", "compiler/libcompiler.a", "util/libmesa_util.a"]
    else:
        entry = next(e for e in entries
                     if f"libpanvk_v15.a.p/csf_panvk_vX_cmd_{unit}.c.o" in e["command"])
        libs = ["panfrost/lib/libpan-arch-v15.a", "panfrost/lib/libpanfrost_lib.a",
                "vulkan/runtime/libvulkan_runtime.a", "vulkan/runtime/libvulkan_lite_runtime.a",
                "util/libmesa_util.a", "vulkan/util/libvulkan_util.a"]
    flags = shlex.split(entry["command"].split(" -MD ")[0])
    if "-c" in flags or "-o" in flags:
        raise ValueError("unrecognized Meson compile command")
    source = Path(__file__).with_name(exe.name + ".c").resolve()
    # Keep the native build's NIR assertions and validation for shader tests.
    if unit not in ("shader", "nir"):
        flags.append("-DNDEBUG")
    subprocess.run([*flags, "-fno-strict-aliasing", "-ffunction-sections",
                    "-fdata-sections", "-Wl,--gc-sections",
                    "-o", exe, source, "-Wl,--start-group", *("src/" + f for f in libs),
                    "-Wl,--end-group", "-lm", "-lz", "-lzstd"], cwd=build, check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("build", type=Path, help="native, built Mesa tree with PanVK v15")
    p.add_argument("--events", type=Path, help="optional uncompressed PANVK_G2_TRACE log")
    args = p.parse_args()
    grids = []
    if args.events:
        with args.events.open() as log:
            for line in log:
                m = re.search(r" dispatch (\d+)x(\d+)x(\d+) sh=", line)
                if m:
                    grids.append(" ".join(m.groups()) + "\n")
        if not grids:
            p.error("no direct dispatches in the trace")
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "check_draw_params"
        build_test(args.build.resolve(), exe, "draw")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_used_vb"
        build_test(args.build.resolve(), exe, "draw")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_attachment_reads"
        build_test(args.build.resolve(), exe, "draw")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_promo_copy"
        build_test(args.build.resolve(), exe, "draw")
        subprocess.run([exe], check=True, env=dict(os.environ, PANVK_G2_PROMO_REUSE="1"))
        exe = Path(tmp) / "check_wls_transpose"
        build_test(args.build.resolve(), exe, "shader")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_horizontal_filter"
        build_test(args.build.resolve(), exe, "shader")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_shared_loop"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_shared_select"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_shared_limit"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_store_lea"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_case_masks"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_guarded_channels"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_cbuf_addr"
        build_test(args.build.resolve(), exe, "nir")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_wide_ubo"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_mrt"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_fetch_pair"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_center_varying"
        build_test(args.build.resolve(), exe, "bifrost")
        for enabled in (0, 1):
            subprocess.run([exe, str(enabled)], check=True,
                           env=dict(os.environ, PAN_G2_LATENCY=str(96 | (enabled << 26))))
        exe = Path(tmp) / "check_early_discard"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_wait_reads"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_spill_runs"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_tls_fills"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_uniform_remat"
        build_test(args.build.resolve(), exe, "bifrost")
        subprocess.run([exe], check=True)
        exe = Path(tmp) / "check_dispatch"
        build_test(args.build.resolve(), exe, "dispatch")
        for cfg in range(32):
            print(f"PANVK_G2_DISPATCH_PACK={cfg}", flush=True)
            subprocess.run([exe], input="".join(grids), text=True, check=True,
                           env=dict(os.environ, PANVK_G2_DISPATCH_PACK=str(cfg), PANVK_G2_WLS_PAD="1"))
        exe = Path(tmp) / "check_wls_wait"
        build_test(args.build.resolve(), exe, "buffer")
        for track in (0, 6370, 22754):
            for budget in (-1, 0, 1, 54, 108, 216, 4096):
                subprocess.run([exe], check=True,
                               env=dict(os.environ, PANVK_G2_VT_TRACK=str(track),
                                        PANVK_G2_WLS_BUDGET_MB=str(budget)))


if __name__ == "__main__":
    main()
