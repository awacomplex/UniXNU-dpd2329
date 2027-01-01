#!/usr/bin/env python3
"""Build libDpd2329Touch.a: MT6989 SPI6 + Novatek NT36532E Stage 2A probe."""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path.cwd().resolve()
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import check_object  # noqa: E402


def compile_src(recipe: dict, src: Path, dst: Path, extra_flags=()):
    cmd, args, i = [], recipe["arguments"], 0
    while i < len(args):
        v = args[i]
        if v == recipe["file"]:
            cmd.append(str(src))
        elif v == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif v in ("-MF", "-MT", "-MJ"):
            i += 1
        elif v == "-Xclang" and args[i + 1].startswith("-W"):
            i += 1
        elif not v.startswith("-W"):
            cmd.append(v)
        i += 1
    cmd += [
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter",
        "-I", str(src.parent),
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
        *extra_flags,
    ]
    res = subprocess.run(cmd, cwd=recipe["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
    if res.returncode:
        raise SystemExit(f"[dpd2329-touch] {src.name} compile failed:\n{res.stdout[-6000:]}")


def main() -> int:
    env_dev = Path(os.environ["UNIXNU_DEVICE"]).resolve() if os.environ.get("UNIXNU_DEVICE") else None
    device = env_dev if (env_dev and (env_dev / "drivers/Dpd2329Touch/Dpd2329TouchProbe.cpp").is_file()) else ROOT
    src_dir = device / "drivers/Dpd2329Touch"
    probe_cpp = src_dir / "Dpd2329TouchProbe.cpp"
    perf_cpp = src_dir / "Dpd2329PerfProbe.cpp"
    csf_cpp = src_dir / "Dpd2329GpuCsf.cpp"
    nvt_c = src_dir / "NvtProtocol.c"
    core_c = src_dir / "NvtTouchCore.c"
    if not probe_cpp.is_file() or not perf_cpp.is_file() or not csf_cpp.is_file() or not nvt_c.is_file() or not core_c.is_file():
        raise SystemExit(f"[dpd2329-touch] missing sources under {src_dir}")

    out = ROOT / "build/dpd2329-touch"
    out.mkdir(parents=True, exist_ok=True)
    obj_dir = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    cpp_recipe = json.loads((obj_dir / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))

    probe_o = out / "Dpd2329TouchProbe.o"
    perf_o = out / "Dpd2329PerfProbe.o"
    csf_o = out / "Dpd2329GpuCsf.o"
    nvt_o = out / "NvtProtocol.o"
    core_o = out / "NvtTouchCore.o"
    compile_src(cpp_recipe, probe_cpp, probe_o, ("-Wno-c99-designator", "-Wno-reorder-init-list"))
    compile_src(cpp_recipe, perf_cpp, perf_o, ("-Wno-c99-designator", "-Wno-reorder-init-list"))
    compile_src(cpp_recipe, csf_cpp, csf_o, ("-Wno-c99-designator", "-Wno-reorder-init-list"))

    arch = os.environ.get("UNIXNU_XNU_ARCH", "arm64e")
    ios_ver = os.environ.get("UNIXNU_IOS_VERSION", "27.0")
    triple = f"{arch}-apple-ios{ios_ver}"
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    clang = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "clang"], text=True).strip()
    for c_src, c_obj in ((nvt_c, nvt_o), (core_c, core_o)):
        res = subprocess.run([
            clang, "-target", triple, "-isysroot", sdk, "-mkernel", "-fno-stack-protector",
            "-O2", "-std=gnu11", "-Wall", "-Wno-sign-compare",
            "-I", str(src_dir),
            "-c", str(c_src), "-o", str(c_obj),
        ], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
        if res.returncode:
            raise SystemExit(f"[dpd2329-touch] {c_src.name} compile failed:\n{res.stdout[-6000:]}")
    check_object(probe_o.read_bytes(), "Dpd2329TouchProbe")
    check_object(perf_o.read_bytes(), "Dpd2329PerfProbe")
    check_object(csf_o.read_bytes(), "Dpd2329GpuCsf")
    check_object(nvt_o.read_bytes(), "NvtProtocol")
    check_object(core_o.read_bytes(), "NvtTouchCore")

    lib = out / "libDpd2329Touch.a"
    lib.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(lib), str(probe_o), str(perf_o), str(csf_o), str(nvt_o), str(core_o)], check=True)
    print(f"[dpd2329-touch] Built {lib} ({lib.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
