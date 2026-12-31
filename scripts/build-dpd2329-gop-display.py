#!/usr/bin/env python3
"""Build libDpd2329Gop.a: pure CPU linear GOP scanout (UniXNU GopFramebuffer) for vivo Pad3 Pro macOS 27.3."""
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
        raise SystemExit(f"[dpd2329-gop] {msg}")


def discriminator(name: str) -> int:
    """clang ptrauth_string_discriminator: SipHash-2-4 modulo 0xffff + 1."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack("<2Q", key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from("<Q", data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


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


def main() -> int:
    env_dev = Path(os.environ["UNIXNU_DEVICE"]).resolve() if os.environ.get("UNIXNU_DEVICE") else None
    device = env_dev if (env_dev and (env_dev / "scripts/legacy-display-26C5035r.json").is_file()) else ROOT
    build = os.environ.get("UNIXNU_IPSW_BUILD") or "26C5035r"
    require(ARCH == "arm64e" and IOS_VERSION.split(".")[0] == "27" and build == "26C5035r",
            f"unsupported target arch={ARCH} ios={IOS_VERSION} build={build}")

    abi_path = device / f"scripts/legacy-display-{build}.json"
    probe_src = device / "drivers/Dpd2329Display/Dpd2329LegacyDisplayProbe.cpp"
    gop_dir = ROOT / "drivers/GopFramebuffer"
    gop_src = gop_dir / "NativeLegacyDisplay.cpp"
    require(abi_path.is_file(), f"missing {abi_path}")
    require(probe_src.is_file(), f"missing {probe_src}")
    require(gop_src.is_file(), f"missing {gop_src} (is drivers/GopFramebuffer submodule checked out?)")

    out = ROOT / "build/dpd2329-gop"
    out.mkdir(parents=True, exist_ok=True)

    abi = json.loads(abi_path.read_text())
    base_slots = abi.get("base_slots", 168)
    slide = int(abi["collection_slide"], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi["slots"]]
    D, R, N = abi["display"], abi["request"], abi.get("notify", {})
    prototypes = abi["prototypes"]
    by_slot = {slot: name for name, slot in abi["methods"].items()}

    for slot, symbol, decl in (
        (100, "__ZN25IOMobileFramebufferLegacy13setPropertiesEP8OSObject", "_ZN15IORegistryEntry13setPropertiesEP8OSObject"),
        (471, "__ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv", "_ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv"),
    ):
        require(abi["bindings"].get(symbol) == hex(slots[slot][0]) and slots[slot][1] == discriminator(decl),
                f"invalid original binding for slot {slot}: {symbol}")

    planar_bindings = {"_native_legacy_surface_plane_" + f for f in ("offset", "stride", "width", "height", "element", "size")} | {"_native_legacy_surface_copy_value"}
    has_planar = all(int(abi["bindings"].get(s, "0"), 16) != 0 for s in planar_bindings)
    require(has_planar, "expected full planar IOSurface bindings in 26C5035r fixture")

    pure_target = int(abi["pure_target"], 16)
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}

    renames = []
    for base, (name, suffix) in abi["names"].items():
        cv = "K" if prototypes.get(base, "").endswith(" const") else ""
        mangled = f"_ZN{cv}25IOMobileFramebufferLegacy{len(name)}{name}{suffix}"
        slot = abi["methods"].get(base) or int(base[len("opaque"):])
        require(discriminator(mangled) == slots[slot][1], f"diversity mismatch for {base} -> {name} slot {slot}")
        renames.append(f"#define {base} {name}\n")

    leaves = " ".join(f"LEAF({i})" for i in abi["leaves"])
    macos_consts = (
        "#define NATIVE_LEGACY_MACOS 1\n"
        f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
        f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
        f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
        f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    )
    prot_def = "#define NATIVE_LEGACY_PROTECTION_BITS 1\n" if "protectionBits" in abi["methods"] else ""
    clr_def = "#define NATIVE_LEGACY_CLEAR_SWAP_QUEUE 1\n" if "clear_up_swap_queue_gated" in abi["methods"] else "#define NATIVE_LEGACY_CANCEL_SWAPS 1\n"
    dmb_def = "#define NATIVE_LEGACY_DIGITAL_MODE_BLOCK 1\n" if "getDigitalModeBlock" in abi["methods"] else ""

    header = f"""// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-dpd2329-gop-display.py from {abi_path.name}.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_HAS_PLANAR_IOSURFACE 1
{clr_def}{dmb_def}{prot_def}{macos_consts}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
"""
    for i in range(base_slots, len(slots)):
        if i in by_slot:
            header += f" virtual {prototypes[by_slot[i]]};\n"
        elif i in pure:
            header += f" virtual __attribute__((noreturn)) void opaque{i}()=0;\n"
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
    (out / "OriginalLegacyFramebufferABI.h").write_text(header)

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
            "-I", str(out), "-I", str(gop_dir),
            "-I", str(ROOT / ".cache/xnu-work/osfmk"),
            *extra,
        ]
        res = subprocess.run(cmd, cwd=recipe["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300)
        (out / (dst.stem + ".log")).write_text(res.stdout)
        require(res.returncode == 0, f"{src.name} compile failed:\n{res.stdout[-6000:]}")

    # Stage a private copy of NativeLegacyDisplay.cpp with lock-free start() breadcrumbs.
    staged_gop = out / "NativeLegacyDisplay.cpp"
    src_text = gop_src.read_text(encoding="utf-8")
    patches = [
        (
            'extern "C" void native_legacy_registration_observed(IOService *);',
            'extern "C" void native_legacy_registration_observed(IOService *);\nextern "C" void dpd2329_fb_trace(const char *);',
        ),
        (
            'if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\\n");',
            'dpd2329_fb_trace("DPD2329-FB: S1 attrs\\n");\n                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\\n");\n                dpd2329_fb_trace("DPD2329-FB: S2 after-attrs\\n");',
        ),
        (
            'if(valid)publishDisplayContainer(width,height);',
            'if(valid){dpd2329_fb_trace("DPD2329-FB: S3 container\\n");publishDisplayContainer(width,height);dpd2329_fb_trace("DPD2329-FB: S4 after-container\\n");}',
        ),
        (
            'if(valid)native_legacy_hotplug_notify(this,1);',
            'if(valid){dpd2329_fb_trace("DPD2329-FB: S5 hotplug\\n");native_legacy_hotplug_notify(this,1);dpd2329_fb_trace("DPD2329-FB: S6 after-hotplug\\n");}',
        ),
        (
            'if(!IOMobileFramebufferLegacy::start(provider))return false;',
            'dpd2329_fb_trace("DPD2329-FB: S0 super-start\\n");\n        if(!IOMobileFramebufferLegacy::start(provider))return false;\n        dpd2329_fb_trace("DPD2329-FB: S7 after-super-start\\n");',
        ),
        (
            'if(primary && bootMapping)announcePoweredByFirmware();',
            'if(primary && bootMapping){dpd2329_fb_trace("DPD2329-FB: S8 power-announce\\n");announcePoweredByFirmware();dpd2329_fb_trace("DPD2329-FB: S9 after-power-announce\\n");}',
        ),
        (
            'PMinit();__atomic_store_n(&logicalPM,initialized,__ATOMIC_RELEASE);',
            'dpd2329_fb_trace("DPD2329-FB: S10 pminit\\n");PMinit();__atomic_store_n(&logicalPM,initialized,__ATOMIC_RELEASE);',
        ),
        (
            'startVsync();startDirect();',
            'dpd2329_fb_trace("DPD2329-FB: S11 vsync-direct\\n");startVsync();startDirect();dpd2329_fb_trace("DPD2329-FB: S12 start-done\\n");',
        ),
        (
            'OSObject *timing=native_legacy_ioav_timing(timingData,2,4);',
            'dpd2329_fb_trace("DPD2329-FB: A1 ioav-timing\\n");OSObject *timing=native_legacy_ioav_timing(timingData,2,4);dpd2329_fb_trace("DPD2329-FB: A2 ioav-color\\n");',
        ),
        (
            'setDigitalOutMode(kDisplayColorID,kDisplayTimingID)==kIOReturnSuccess &&',
            '(dpd2329_fb_trace("DPD2329-FB: A3 set-digital-mode\\n"), setDigitalOutMode(kDisplayColorID,kDisplayTimingID)==kIOReturnSuccess) &&',
        ),
        (
            'void kickSwapQueue() override {',
            'void kickSwapQueue() override {\n        static uint32_t dk=0; if(++dk<=6u) dpd2329_fb_trace("DPD2329-FB: K0 kickSwapQueue\\n");',
        ),
        (
            'if(enabled!=1 || !logicalPmReady() || !bootMapping || !primary){stat(3);return;}',
            'if(enabled!=1 || !logicalPmReady() || !bootMapping || !primary){static uint32_t d=0;if(++d<=4u)dpd2329_fb_trace("DPD2329-FB: K1 disabled/pm\\n");stat(3);return;}',
        ),
        (
            'if(transferred) {',
            'if(transferred) {static uint32_t dt=0;if(++dt<=4u)dpd2329_fb_trace("DPD2329-FB: K2 already-xfer\\n");',
        ),
        (
            'if(!request){stat(4);return;}',
            'if(!request){static uint32_t dn=0;if(++dn<=4u)dpd2329_fb_trace("DPD2329-FB: K3 no-req\\n");stat(4);return;}',
        ),
        (
            'if(!isValidated(request)) {',
            'if(!isValidated(request)) {static uint32_t dv=0;if(++dv<=4u)dpd2329_fb_trace("DPD2329-FB: K4 not-val\\n");',
        ),
        (
            'if(presentNotDue(request))return;',
            'if(presentNotDue(request)){static uint32_t dp=0;if(++dp<=4u)dpd2329_fb_trace("DPD2329-FB: K5 not-due\\n");return;}',
        ),
        (
            'if(!surface->metaCast("IOSurface"))return;',
            'if(!surface->metaCast("IOSurface")){static uint32_t ds=0;if(++ds<=4u)dpd2329_fb_trace("DPD2329-FB: K6 no-surf\\n");return;}',
        ),
        (
            'if(!vsyncTimer || vsyncArmed || !vsyncWanted())return;',
            'if(!vsyncTimer || vsyncArmed || !vsyncWanted()){static uint32_t da=0;if(++da<=6u)dpd2329_fb_trace(!vsyncTimer?"DPD2329-FB: AV no-timer\\n":vsyncArmed?"DPD2329-FB: AV armed\\n":"DPD2329-FB: AV not-wanted\\n");return;}',
        ),
    ]
    for old, new in patches:
        require(src_text.count(old) == 1, f"breadcrumb anchor count != 1: {old[:60]}")
        src_text = src_text.replace(old, new)
    staged_gop.write_text(src_text, encoding="utf-8")

    gop_obj = out / "NativeLegacyDisplay.o"
    compile_cpp(staged_gop, gop_obj)
    raw = gop_obj.read_bytes()
    check_object(raw, "NativeLegacyDisplay")

    # Verify exact PAC vtable layout & diversities against legacy-display-26C5035r.json
    image = macho(raw)
    st = next(p for c, p, _ in image["commands"] if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", raw, st + 8)
    symbols = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from("<IBBHQ", raw, sy + i * 16)
        symbols.append((raw[strings + ix:raw.index(b"\0", strings + ix)].decode(), va, kind))
    vtable = next(va for name, va, _ in symbols if name == "__ZTV19NativeLegacyDisplay")
    entries = {}
    for seg in image["segments"]:
        for sec in seg["sections"]:
            if sec["va"] <= vtable < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", raw, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", raw, ro + i * 8)
                    if (bits >> 27) & 1 and (bits >> 25) & 3 == 3 and (bits >> 28) == 11:
                        word = struct.unpack_from("<Q", raw, sec["fileoff"] + offset)[0]
                        entries[sec["va"] + offset] = (symbols[bits & 0xffffff][0], word)
    compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
    require(all(compiled) and (vtable + 16 + len(slots) * 8) not in entries, f"exact {len(slots)}-entry vtable required")
    for i, (name, word) in enumerate(compiled):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xffff) == slots[i][1],
                f"slot {i} ({name}) bad PAC diversity (expected {slots[i][1]:#x})")

    family = range(*(int(x, 16) for x in abi["family_text"]))
    bindings = {n: int(v, 16) + slide for n, v in abi["bindings"].items()}
    owned, native = [], []
    for i, (name, _) in enumerate(compiled):
        if name.startswith(("__ZN19NativeLegacyDisplay", "__ZNK19NativeLegacyDisplay")):
            owned.append(i)
        elif "25IOMobileFramebufferLegacy" in name:
            require(i not in pure, f"abstract original slot {i} left unresolved")
            require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, f"conflicting address for {name}")
            bindings[name] = slots[i][0] + slide
        else:
            require(i < base_slots and slots[i][0] not in family, f"slot {i} ({name}) not inherited unchanged")
            native.append(i)
    require(pure <= set(owned), "not every abstract original slot implemented")
    undefined = {n for n, _, k in symbols if k == 1 and "IOMobileFramebufferLegacy" in n}
    require(undefined <= set(bindings), f"unbound original-class imports: {sorted(undefined - set(bindings))}")

    sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    objcopy = tool("llvm-objcopy")
    gop_late = out / "NativeLegacyDisplay.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp", gop_obj, gop_late])

    probe_obj = out / "Dpd2329LegacyDisplayProbe.o"
    compile_cpp(probe_src, probe_obj)

    DATA = {"__ZN25IOMobileFramebufferLegacy10gMetaClassE", "__ZTV25IOMobileFramebufferLegacy"}
    text_s, addr_s = ".text\n.p2align 2\n", ""
    for name, va in sorted(bindings.items()):
        if name in DATA:
            addr_s += f".globl {name}\n.set {name}, {va:#x}\n"
        else:
            addr_s += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
            text_s += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (out / "original-bindings.S").write_text(text_s)
    (out / "original-addresses.S").write_text(addr_s)
    for stem in ("original-bindings", "original-addresses"):
        run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", out / f"{stem}.S", "-o", out / f"{stem}.o"])

    lib = out / "libDpd2329Gop.a"
    lib.unlink(missing_ok=True)
    run(["xcrun", "ar", "rcs", lib, gop_late, probe_obj, out / "original-bindings.o", out / "original-addresses.o"])
    print(f"[dpd2329-gop] Built {lib} ({lib.stat().st_size} B): {len(owned)} owned, {len(native)} native, {len(bindings)} bindings, {len(slots)} slots PAC-verified")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
