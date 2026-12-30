#!/usr/bin/env python3
"""Build libDpd2329Ufs.a: arm64e macOS 27.3 MT6989 native UFS (TARGET_OS_OSX=1)."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path.cwd().resolve()
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
from unixnu.util import tool


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main() -> int:
    tree = Path.cwd().resolve()
    env_dev = Path(os.environ["UNIXNU_DEVICE"]).resolve() if os.environ.get("UNIXNU_DEVICE") else None
    device = env_dev if (env_dev and (env_dev / "drivers/NativeMtkUfs/NativeMtkUfs.cpp").is_file()) else tree
    ufs_src = device / "drivers/NativeMtkUfs/NativeMtkUfs.cpp"
    start_src = device / "drivers/NativeMtkUfs/SourceStorageMtk.cpp"
    storage = (tree / "refer/IOStorageFamily").resolve()
    if not ufs_src.is_file() or not start_src.is_file():
        raise SystemExit(f"[dpd2329-ufs] missing driver sources under {device}")

    build = load_helper("source_compile", tree / "scripts/build-sheng-source-drivers.py")
    headers = load_helper("source_headers", tree / "scripts/prepare-storage-headers.py")
    target = load_helper("source_target", tree / "scripts/kernel_target.py")

    out = tree / "build/dpd2329-ufs"
    out.mkdir(parents=True, exist_ok=True)
    headers.prepare(storage, "7edb88fbae296fb7c8ce2f64e115e116e566d51c", out / "headers")

    base = out / "IOBlockStorageDevice.cpp"
    original = (storage / "IOBlockStorageDevice.cpp").read_text()
    macro = "OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)"
    if original.count(macro) != 1:
        raise SystemExit("[dpd2329-ufs] Pinned IOBlockStorageDevice macro changed")
    base.write_text(original.replace(macro, """
extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)
"""))

    osx = out / "macos-target.h"
    osx.write_text(
        "/* Generated: macOS IOStorageFamily ABI on iOS-triple arm64e kernel. */\n"
        "#include <TargetConditionals.h>\n"
        "#undef TARGET_OS_OSX\n"
        "#define TARGET_OS_OSX 1\n"
    )

    obj = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    cpp = json.loads((obj / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))
    includes = ["-I", str(out / "headers/include"), "-I", str(tree / ".cache/xnu-work/osfmk")]
    flags = ["-include", str(osx)]

    objcopy = tool("llvm-objcopy")
    objects = []
    for src in (base, ufs_src, start_src):
        output = out / (src.stem + ".o")
        cmd = build.compile_command(cpp, src, output, includes, flags)
        if src == base:
            cmd.append("-Wno-error")
        res = subprocess.run(cmd, cwd=cpp["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / (src.stem + ".log")).write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"[dpd2329-ufs] {src.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(output.read_bytes(), src.name)
        if src.name in ("IOBlockStorageDevice.cpp", "NativeMtkUfs.cpp"):
            late = output.with_suffix(".late.o")
            subprocess.run(
                [objcopy, "--remove-section=__DATA,__mod_init_func",
                 f"--globalize-symbol=__GLOBAL__sub_I_{src.name}", str(output), str(late)],
                check=True,
            )
            output = late
        objects.append(output)

    lib = out / "libDpd2329Ufs.a"
    lib.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(lib), *map(str, objects)], check=True)
    print(f"[dpd2329-ufs] Built {lib} ({lib.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
