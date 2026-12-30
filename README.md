# UniXNU-dpd2329 (vivo Pad3 Pro / PA2473 / MT8796)

Experimental UniXNU Format 2 board repository for the **vivo Pad3 Pro** (`dpd2329`, MediaTek MT8796 / MT6989 Dimensity 9300, 8 GiB RAM, 3096×2064 dual-DSI BOE NT36532E video-mode panel).

## Safety First
- **Zero UFS writes during UEFI bring-up**: `uefi-dpd2329` intentionally omits `MtkUfsDxe` and the UEFI UFS/SCSI stack to avoid the unresolved MT6989 BROM brick incident recorded in `Silicium-Rothko`.
- **Dual-slot protection**: Existing Android 16 (`_a`) and Ubuntu 24.04 (`_b`) partitions must NOT be overwritten; test UEFI strictly via `fastboot boot boot_uefi_dpd2329.img`.

## Bring-up Stages
1. **Stage 1 (UEFI + EL1 PAC Verification)**: Build `Platforms/Vivo/dpd2329Pkg` in `uefi-dpd2329`, pack `boot_uefi_dpd2329.img`, boot via `fastboot boot`, verify 3096×2064 GOP display + pstore logging (`0x48090000 + 0xD0000`) + EL1 `APIAKey` / `PACIA` / `AUTIA` PASS.
2. **Stage 2 (macOS 27.3 `26C5035r` Cloud Build)**: Once EL1 PAC passes, push this board repo + fork `UniXNU/UniXNU` and run the `macos.yml` GitHub Actions workflow on `macos-26` (`Xcode 26.6`) with `defconfig = dpd2329_macos_defconfig`, `os = macos-27`.
