#!/usr/bin/env python3
"""Build libDpd2329MacosCompat.a: PAC-verified SoftwareAES (IOAESAccelerator) + minimal en0 (IOEthernetController)."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path.cwd().resolve()
if str(ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import ARCH, IOS_VERSION, TRIPLE, check_object  # noqa: E402
from unixnu.util import tool  # noqa: E402


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(f"[dpd2329-compat] {msg}")


def macho(data: bytes):
    magic, cpu, _, _, count = struct.unpack_from("<5I", data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, "expected arm64 Mach-O object")
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from("<2I", data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                sections.append({
                    "name": data[at:at + 16].rstrip(b"\0").decode(),
                    "va": va, "size": length, "fileoff": fileoff, "command_offset": at,
                })
            segments.append({"sections": sections})
        offset += size
    return {"commands": commands, "segments": segments}


def object_symbols(data: bytes):
    st = next(p for c, p, _ in macho(data)["commands"] if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from("<IBBHQ", data, sy + i * 16)
        found.append((data[strings + ix:data.index(b"\0", strings + ix)].decode(), va, kind))
    return found


def object_vtable(data: bytes, found, name: str, count: int):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for seg in macho(data)["segments"]:
        for sec in seg["sections"]:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", data, ro + i * 8)
                    if (bits >> 27) & 1 and (bits >> 25) & 3 == 3 and (bits >> 28) == 11:
                        entries[sec["va"] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from("<Q", data, sec["fileoff"] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def main() -> int:
    env_dev = Path(os.environ["UNIXNU_DEVICE"]).resolve() if os.environ.get("UNIXNU_DEVICE") else None
    device = env_dev if (env_dev and (env_dev / "scripts/software-aes-26C5035r.json").is_file()) else ROOT
    build = os.environ.get("UNIXNU_IPSW_BUILD") or "26C5035r"
    require(ARCH == "arm64e" and IOS_VERSION.split(".")[0] == "27" and build == "26C5035r",
            f"unsupported target arch={ARCH} ios={IOS_VERSION} build={build}")

    out = ROOT / "build/dpd2329-compat"
    out.mkdir(parents=True, exist_ok=True)
    sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    macsdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    objcopy = tool("llvm-objcopy")

    recipe = json.loads((ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))

    def compile_cpp(src: Path, dst: Path, extra=()):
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
            "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
            "-Wno-c99-designator", "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-I", str(ROOT / ".cache/xnu-work/osfmk"),
            *extra,
        ]
        res = subprocess.run(cmd, cwd=recipe["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        (out / (dst.stem + ".log")).write_text(res.stdout)
        require(res.returncode == 0, f"{src.name} compile failed:\n{res.stdout[-6000:]}")

    def emit_bindings(prefix: str, bindings: dict):
        text_s, addr_s = ".text\n.p2align 2\n", ""
        for name, va in sorted(bindings.items()):
            if name.endswith("10gMetaClassE") or name.startswith("__ZTV"):
                addr_s += f".globl {name}\n.set {name}, {va:#x}\n"
            else:
                addr_s += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
                text_s += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
        (out / f"{prefix}-bindings.S").write_text(text_s)
        (out / f"{prefix}-addresses.S").write_text(addr_s)
        objs = []
        for stem in (f"{prefix}-bindings", f"{prefix}-addresses"):
            o = out / f"{stem}.o"
            run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", out / f"{stem}.S", "-o", o])
            objs.append(o)
        return objs

    objs = []

    # 1. SoftwareAES (NativeAES, IOAESAccelerator)
    aes_abi = json.loads((device / f"scripts/software-aes-{build}.json").read_text())
    slide = int(aes_abi["collection_slide"], 16)
    base_slots = aes_abi.get("base_slots", 168)
    aes_src = ROOT / "drivers/SoftwareAES/NativeAES.cpp"
    require(aes_src.is_file(), f"missing {aes_src}")
    require(int(aes_abi["instance_size"], 16) == 0x120, "unexpected IOAESAccelerator instance_size")

    aes_obj = out / "NativeAES.o"
    compile_cpp(aes_src, aes_obj, ("-DNATIVE_AES_DARWIN26=1", "-I", str(ROOT / "drivers/SoftwareAES")))
    aes_raw = aes_obj.read_bytes()
    check_object(aes_raw, "NativeAES")
    aes_found = object_symbols(aes_raw)
    aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi["slots"]]
    aes_pure = int(aes_abi["pure_target"], 16)
    aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi["bindings"].items()}
    aes_family = ("19IOCryptoAccelerator", "16IOAESAccelerator")
    aes_entries = object_vtable(aes_raw, aes_found, "__ZTV9NativeAES", len(aes_slots) + 1)
    require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)], "exact NativeAES vtable")
    for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == aes_slots[i][1],
                f"NativeAES slot {i} ({name}) bad PAC diversity")
        if name.startswith(("__ZN9NativeAES", "__ZNK9NativeAES")):
            continue
        if any(c in name for c in aes_family):
            require(aes_slots[i][0] != aes_pure, f"NativeAES slot {i} unresolved abstract")
            require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                    f"NativeAES slot {i} ({name}) conflicting addr")
        else:
            require(i < base_slots, f"NativeAES slot {i} ({name}) unexpected non-base inherit")
    aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
    require(not (aes_used - set(aes_bindings)), f"unbound AES imports: {sorted(aes_used - set(aes_bindings))}")
    aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(("__ZN9NativeAES", "__ZNK9NativeAES")) and any(c in e[0] for c in aes_family)}
    aes_late = out / "NativeAES.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp", aes_obj, aes_late])
    aes_probe = out / "Dpd2329SoftwareAesProbe.o"
    compile_cpp(device / "drivers/Dpd2329MacosCompat/Dpd2329SoftwareAesProbe.cpp", aes_probe)
    objs += [aes_late, aes_probe, *emit_bindings("aes", {n: aes_bindings[n] for n in aes_used})]
    print(f"[dpd2329-compat] SoftwareAES: {len(aes_used)} bindings, {len(aes_slots)} slots PAC-verified")

    # 2. Minimal en0 (Dpd2329Ethernet, IOEthernetController) for IOTimeSyncFamily / clocksyncd / WindowServer
    eth_abi = json.loads((device / f"scripts/net-ether-{build}.json").read_text())
    require(eth_abi["kernelcache_sha256"] == aes_abi["kernelcache_sha256"], "Ethernet fixture mismatch")
    ionet = ROOT / ".cache/IONetworkingFamily-188"
    if not (ionet / "IONetworkController.h").is_file():
        subprocess.run(["git", "clone", "-q", "--depth", "1", "--branch", "IONetworkingFamily-188",
                        "https://github.com/apple-oss-distributions/IONetworkingFamily.git", str(ionet)], check=True)
    ionet_inc = out / "include/IOKit"
    ionet_inc.mkdir(parents=True, exist_ok=True)
    if not (ionet_inc / "network").exists():
        (ionet_inc / "network").symlink_to(ionet)

    eth_obj = out / "Dpd2329Ethernet.o"
    compile_cpp(
        device / "drivers/Dpd2329MacosCompat/Dpd2329Ethernet.cpp",
        eth_obj,
        ("-I", str(out / "include"), "-idirafter", f"{macsdk}/System/Library/Frameworks/Kernel.framework/Headers",
         f'-DDPD2329_ETHERNET_CONTROLLER_SIZE={eth_abi["instance_size"]}'),
    )
    eth_raw = eth_obj.read_bytes()
    check_object(eth_raw, "Dpd2329Ethernet")
    eth_found = object_symbols(eth_raw)
    eth_pure = int(eth_abi["pure_target"], 16)
    eth_bindings = {n: int(v, 16) + slide for n, v in eth_abi["bindings"].items()}
    eth_family = tuple(f"{len(c)}{c}" for c in ("IONetworkController", "IOEthernetController", "IONetworkMedium",
                                                 "IONetworkInterface", "IOEthernetInterface", "IOOutputQueue"))
    eth_used = {n for n, _, k in eth_found if k == 1 and any(c in n for c in eth_family)}
    eth_slots = [(int(t, 16), int(d, 16)) for t, d in eth_abi["slots"]]
    eth_entries = object_vtable(eth_raw, eth_found, "__ZTV15Dpd2329Ethernet", len(eth_slots) + 1)
    require(all(eth_entries[:len(eth_slots)]) and not eth_entries[len(eth_slots)], "exact Dpd2329Ethernet vtable")
    eth_own = ("__ZN15Dpd2329Ethernet", "__ZNK15Dpd2329Ethernet")
    override_slot = {}
    for i, (name, word) in enumerate(eth_entries[:len(eth_slots)]):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == eth_slots[i][1],
                f"Dpd2329Ethernet slot {i} ({name}) bad PAC diversity")
        if name.startswith(eth_own):
            tail = name[len(eth_own[0]) if name.startswith(eth_own[0]) else len(eth_own[1]):]
            override_slot[tail] = i
        elif any(c in name for c in eth_family):
            require(eth_slots[i][0] != eth_pure, f"Dpd2329Ethernet slot {i} unresolved abstract")
            require(eth_bindings.setdefault(name, eth_slots[i][0] + slide) == eth_slots[i][0] + slide,
                    f"Dpd2329Ethernet slot {i} ({name}) conflicting addr")
        else:
            require(i < base_slots, f"Dpd2329Ethernet slot {i} ({name}) unexpected non-base inherit")
    for name in sorted(eth_used - set(eth_bindings)):
        for q in ("__ZN20IOEthernetController", "__ZNK20IOEthernetController"):
            if name.startswith(q) and name[len(q):] in override_slot:
                eth_bindings[name] = eth_slots[override_slot[name[len(q):]]][0] + slide
                break
    eth_used |= {e[0] for e in eth_entries[:len(eth_slots)] if not e[0].startswith(eth_own) and any(c in e[0] for c in eth_family)}
    require(not (eth_used - set(eth_bindings)), f"unbound Ethernet imports: {sorted(eth_used - set(eth_bindings))}")
    eth_late = out / "Dpd2329Ethernet.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_Dpd2329Ethernet.cpp", eth_obj, eth_late])
    objs += [eth_late, *emit_bindings("eth", {n: eth_bindings[n] for n in eth_used})]
    print(f"[dpd2329-compat] Dpd2329Ethernet: {len(eth_used)} bindings, {len(eth_slots)} slots PAC-verified")

    # 3. Absolute Mouse pointer (Dpd2329HidPointer, IOHIDDevice) for macOS 27.3 Stage 2B
    hid_abi_path = device / f"scripts/hid-device-{build}.json"
    hid_src = device / "drivers/Dpd2329Touch/Dpd2329HidPointer.cpp"
    if hid_abi_path.is_file() and hid_src.is_file():
        hid_abi = json.loads(hid_abi_path.read_text())
        require(hid_abi["kernelcache_sha256"] == aes_abi["kernelcache_sha256"], "HID fixture mismatch")
        hid_repo = ROOT / "refer/IOHIDFamily"
        if not (hid_repo / "IOHIDFamily/IOHIDDevice.h").is_file():
            hid_repo = ROOT / ".cache/IOHIDFamily-2238.120.5"
            if not (hid_repo / "IOHIDFamily/IOHIDDevice.h").is_file():
                subprocess.run(["git", "clone", "-q", "--depth", "1", "--branch", "IOHIDFamily-2238.120.5",
                                "https://github.com/apple-oss-distributions/IOHIDFamily.git", str(hid_repo)], check=True)
        hid_inc = out / "include/IOKit/hid"
        hidsys_inc = out / "include/IOKit/hidsystem"
        hid_inc.mkdir(parents=True, exist_ok=True)
        hidsys_inc.mkdir(parents=True, exist_ok=True)
        for h in sorted((hid_repo / "IOHIDFamily").glob("*.h")):
            (hid_inc / h.name).write_bytes(h.read_bytes())
        if (hid_repo / "IOHIDSystem/IOKit/hidsystem").is_dir():
            for h in sorted((hid_repo / "IOHIDSystem/IOKit/hidsystem").glob("*.h")):
                (hidsys_inc / h.name).write_bytes(h.read_bytes())
        osx_h = out / "macos-hid-target.h"
        osx_h.write_text(
            "/* Generated: macOS IOHIDFamily ABI on iOS-triple arm64e kernel. */\n"
            "#include <TargetConditionals.h>\n"
            "#undef TARGET_OS_OSX\n"
            "#define TARGET_OS_OSX 1\n"
        )
        hid_obj = out / "Dpd2329HidPointer.o"
        compile_cpp(
            hid_src, hid_obj,
            ("-include", str(osx_h), "-I", str(out / "include"),
             "-idirafter", f"{macsdk}/System/Library/Frameworks/Kernel.framework/Headers",
             f'-DDPD2329_HID_DEVICE_SIZE={hid_abi["instance_size"]}'),
        )
        hid_raw = hid_obj.read_bytes()
        check_object(hid_raw, "Dpd2329HidPointer")
        hid_found = object_symbols(hid_raw)
        hid_pure = int(hid_abi["pure_target"], 16)
        hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi["bindings"].items()}
        hid_family = ("11IOHIDDevice",)
        hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi["slots"]]
        hid_entries = object_vtable(hid_raw, hid_found, "__ZTV17Dpd2329HidPointer", len(hid_slots) + 1)
        require(all(hid_entries[:len(hid_slots)]) and not hid_entries[len(hid_slots)], "exact Dpd2329HidPointer vtable")
        hid_own = ("__ZN17Dpd2329HidPointer", "__ZNK17Dpd2329HidPointer")
        hid_base = hid_abi.get("base_slots", base_slots)
        for i, (name, word) in enumerate(hid_entries[:len(hid_slots)]):
            require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == hid_slots[i][1],
                    f"Dpd2329HidPointer slot {i} ({name}) bad PAC diversity")
            if name.startswith(hid_own):
                continue
            elif any(c in name for c in hid_family):
                require(hid_slots[i][0] != hid_pure, f"Dpd2329HidPointer slot {i} unresolved abstract")
                require(hid_bindings.setdefault(name, hid_slots[i][0] + slide) == hid_slots[i][0] + slide,
                        f"Dpd2329HidPointer slot {i} ({name}) conflicting addr")
            else:
                require(i < hid_base, f"Dpd2329HidPointer slot {i} ({name}) unexpected non-base inherit")
        hid_used = {n for n, _, k in hid_found if k == 1 and any(c in n for c in hid_family)}
        hid_used |= {e[0] for e in hid_entries[:len(hid_slots)] if not e[0].startswith(hid_own) and any(c in e[0] for c in hid_family)}
        require(not (hid_used - set(hid_bindings)), f"unbound HID imports: {sorted(hid_used - set(hid_bindings))}")
        hid_late = out / "Dpd2329HidPointer.late.o"
        run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_Dpd2329HidPointer.cpp", hid_obj, hid_late])
        objs += [hid_late, *emit_bindings("hid", {n: hid_bindings[n] for n in hid_used})]
        print(f"[dpd2329-compat] Dpd2329HidPointer: {len(hid_used)} bindings, {len(hid_slots)} slots PAC-verified")

    lib = out / "libDpd2329MacosCompat.a"
    lib.unlink(missing_ok=True)
    run(["xcrun", "ar", "rcs", lib, *objs])
    print(f"[dpd2329-compat] Built {lib} ({lib.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
