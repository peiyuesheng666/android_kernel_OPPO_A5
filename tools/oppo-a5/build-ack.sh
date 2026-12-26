#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
a5_source=$(cd -- "$(dirname -- "$0")/../.." && pwd)
a5_output=${A5_OUT:-"${a5_source}-out"}
: "${A5_CLANG_DIR:?Set A5_CLANG_DIR to an LLVM >=17 bin directory}"
a5_jobs=${A5_JOBS:-$(nproc)}
mkdir -p -- "$a5_output"
a5_make=(make -C "$a5_source" O="$a5_output" ARCH=arm64 LOCALVERSION= \
    "LLVM=${A5_CLANG_DIR%/}/" "PAHOLE=${A5_PAHOLE:-pahole}" -j"$a5_jobs")
a5_fragments=("$a5_source/arch/arm64/configs/oppo_a5_ack.fragment")
case "${A5_ACK_PROFILE:-default}" in
    default) ;;
    lk-probe)
        : "${A5_VENDOR_DIR:?Set A5_VENDOR_DIR to the PBAM00 vendor source checkout}"
        python3 "$a5_source/tools/oppo-a5/stage-gpu-firmware.py" \
            --vendor "$A5_VENDOR_DIR" --out "$a5_output"
        a5_fragments+=("$a5_source/arch/arm64/configs/oppo_a5_lk_probe.fragment"
                       "$a5_output/a5-gpu-firmware.fragment")
        ;;
    *) echo "Unknown A5_ACK_PROFILE: $A5_ACK_PROFILE" >&2; exit 2 ;;
esac
a5_dtb_name="sdm450-oppo-a5"
case "${A5_ACK_PANEL:-boe-lsi7at0}" in
    boe-lsi7at0) ;;
    tianma-nt36525)
        a5_fragments+=("$a5_source/arch/arm64/configs/oppo_a5_tianma_nt36525.fragment")
        a5_dtb_name="sdm450-oppo-a5-tianma-nt36525"
        ;;
    *) echo "Unknown A5_ACK_PANEL: $A5_ACK_PANEL" >&2; exit 2 ;;
esac
a5_config_inputs=$(sha256sum "$a5_source/arch/arm64/configs/gki_defconfig" "${a5_fragments[@]}")
if [[ ! -f "$a5_output/.config" || ! -f "$a5_output/.a5-config-inputs" ]] || \
    [[ "$(cat "$a5_output/.a5-config-inputs")" != "$a5_config_inputs" ]]; then
    "${a5_make[@]}" gki_defconfig
    (cd "$a5_source" && scripts/kconfig/merge_config.sh -m -O "$a5_output" \
        "$a5_output/.config" "${a5_fragments[@]}")
    "${a5_make[@]}" olddefconfig
    printf '%s\n' "$a5_config_inputs" > "$a5_output/.a5-config-inputs"
fi
if [[ $# -eq 0 ]]; then
    set -- Image.gz "qcom/${a5_dtb_name}.dtb"
fi
"${a5_make[@]}" "$@"
if [[ -f "$a5_output/arch/arm64/boot/dts/qcom/${a5_dtb_name}.dtb" ]]; then
    python3 "$a5_source/tools/oppo-a5/prepare-lk-dtb.py" \
        "$a5_output/arch/arm64/boot/dts/qcom/${a5_dtb_name}.dtb" \
        "$a5_output/arch/arm64/boot/dts/qcom/${a5_dtb_name}-lk.dtb"
fi
