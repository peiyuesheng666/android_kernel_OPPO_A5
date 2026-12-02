# OPPO A5 PBAM00 kernel

Linux 4.19.325 for OPPO A5 PBAM00 (project 18031, Snapdragon 450).

- Kernel configuration: `arch/arm64/configs/oppo_a5_419_defconfig`.
- Board source: `arch/arm64/boot/dts/vendor/oppo-a5/sdm450-pmi632.dts`.
- Kernel image: `Image.gz-dtb`, with the selected A5 DTB and LK overlay symbols.
- Filesystems: ext4 and F2FS; the ROM device configuration supplies mount policy.
- Root implementation: pinned SukiSU Nova v3.0.0 with A5 compatibility code.

For the complete Android build, place this repository at `kernel/oppo/PBAM00`
and use the matching `device/oppo/PBAM00` and `vendor/oppo/PBAM00` repositories.
The A5 device build entry selects the toolchain, legacy audio sources, kernel
flags, exported UAPI preparation, boot layout and formal validation rules.
Install the required build dependencies before invoking that entry.

A configuration-only check uses:

```sh
make O=out ARCH=arm64 HOSTCFLAGS="-O2 -fcommon" oppo_a5_419_defconfig
```

The repository preserves upstream Linux documentation and license files.
See `COPYING` and `LICENSES/`; individual imported files retain their notices.
