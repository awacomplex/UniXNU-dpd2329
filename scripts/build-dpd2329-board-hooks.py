#!/usr/bin/env python3
"""Build libDpd2329Board.a providing optional board-level hook definitions for vivo Pad3 Pro (dpd2329)."""
import os
import subprocess
from pathlib import Path

SRC = r"""
#include <stdbool.h>
#include <stdint.h>

/* ArmCpu optional platform sleep/idle hooks (NULL = disabled during early bring-up). */
void (*arm64_platform_sleep_hook)(int boot_cpu) = 0;
int (*arm64_platform_idle_enter_hook)(void *cpu_id, int no_local_timer, int (*poll_fn)(void)) = 0;
void (*arm64_platform_idle_resume_hook)(void *cpu_id) = 0;

/* Optional board state globals referenced by ArmCpu / macOS 27.3 patches. */
volatile uint32_t native_legacy_panel_off = 0;
volatile uint32_t native_external_display_active = 0;
volatile uint32_t sheng_system_sleeping = 0;
volatile int native_gpu_addon_stage = 0;
volatile int native_owner_root_accepted = 0;
volatile int native_owner_root_mount_device = -1; /* NODEV */

bool sheng_sched_has_active_gpu_render(void) {
    return false;
}

void native_exit_trace(int pid, const char *name, int status) {
    (void)pid;
    (void)name;
    (void)status;
}
"""


def main() -> int:
    tree = Path.cwd()
    out_dir = tree / "build" / "dpd2329-board"
    out_dir.mkdir(parents=True, exist_ok=True)
    src = out_dir / "dpd2329_board_hooks.c"
    obj = out_dir / "dpd2329_board_hooks.o"
    lib = out_dir / "libDpd2329Board.a"

    src.write_text(SRC, encoding="utf-8")

    arch = os.environ.get("UNIXNU_XNU_ARCH", "arm64e")
    ios_ver = os.environ.get("UNIXNU_IOS_VERSION", "27.0")
    triple = f"{arch}-apple-ios{ios_ver}"

    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    clang = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "clang"], text=True).strip()
    ar = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--find", "ar"], text=True).strip()

    subprocess.check_call([
        clang,
        "-target", triple,
        "-isysroot", sdk,
        "-mkernel",
        "-fno-stack-protector",
        "-O2",
        "-Wall",
        "-Werror",
        "-c", str(src),
        "-o", str(obj),
    ])
    if lib.exists():
        lib.unlink()
    subprocess.check_call([ar, "rcs", str(lib), str(obj)])
    print(f"[dpd2329] Built {lib} ({lib.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
