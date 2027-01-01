#!/bin/bash
# Usage (in WSL/Linux): ./build.sh [qemu-source-dir]
# Fetches the pinned QEMU commit if needed, adds the phones' files and builds.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=${1:-$HOME/msm8916-qemu/qemu}
build=${BUILD:-build}     # Directory below the source
commit=096b0687e608d8b29fb16768af27c46bb4a44da1

if [ ! -d "$src/.git" ]; then
    git init -q "$src"
    git -C "$src" fetch -q --depth 1 https://gitlab.com/qemu-project/qemu.git "$commit"
    git -C "$src" checkout -q FETCH_HEAD
fi
cd "$src"

for f in $(cd "$here/overlay" && find . -type f); do
    # Only touch changed files, so ninja does not rebuild everything
    cmp -s "$here/overlay/$f" "$f" || {
        mkdir -p "$(dirname "$f")"
        install -m 644 "$here/overlay/$f" "$f"
    }
done

# Changes to QEMU's own files: apply all of them to the original files elsewhere
# and copy what differs, so an older set of changes in the source is replaced
patched=$(mktemp -d)
trap 'rm -rf "$patched"' EXIT
files=$(sed -n 's,^+++ b/,,p' "$here"/patches/*.patch | sort -u)
git archive HEAD -- $files | tar -x -C "$patched"
for p in "$here"/patches/*.patch; do
    (cd "$patched" && GIT_CEILING_DIRECTORIES=$(dirname "$patched") git apply "$p")
done
for f in $files; do
    cmp -s "$patched/$f" "$f" || install -m 644 "$patched/$f" "$f"
done

# Start from pristine build files, so this script alone decides the lists
git checkout -q hw/*/Kconfig hw/*/meson.build
rm -f hw/arm/dragonboard410c.c

add() { # file marker text
    grep -q "$2" "$1" || printf '%s\n' "$3" >> "$1"
}
add hw/arm/Kconfig 'config MSM8916' '
config MSM8916
    bool
    select ARM_GIC
    select ARM_V7M
    select HEX_QTIMER
    select MSM8916_GCC
    select MSM8916_MPM
    select MSM8916_TLMM
    select MSM_SDHCI
    select MSM8916_REGS
    select MSM8916_RPM
    select MSM_CE
    select MSM_CI_UDC
    select MSM_QUP_I2C
    select MSM_MDSS
    select MSM_A3XX
    select QCOM_BAM
    select MSM_SMMU
    select MSM_SPMI
    select MSM_UARTDM
    select UNIMP

config MSM8916_BOARDS
    bool
    default y
    depends on TCG && AARCH64
    select MSM8916
    select FT6436
    select IDLE_SKIPPER
    select SMB1360
    select WT88047_SENSORS

config FAIRPHONE4
    bool
    default y
    depends on TCG && AARCH64
    select ARM_GIC
    select HEX_QTIMER
    select MSM_CE
    select MSM_SMMU
    select ARM_V7M
    select QCOM_BAM
    select QCOM_DWC3_UDC
    select HX83112A
    select MSM_A6XX
    select MSM_MDSS
    select CAMERA_CHIP
    select PM8008
    select QCOM_CCI
    select QCOM_GENI_I2C
    select QCOM_GENI_UART
    select QCOM_IPCC
    select QCOM_IPA
    select QCOM_MODEM
    select QCOM_WCN3990
    select QCOM_PDC
    select QCOM_PMIC_ARB
    select QCOM_RPMH
    select QCOM_UFS
    select MSM_SDHCI
    select SM6350_GCC
    select SM6350_TLMM
    select SM7225_CAMERA
    select SM7225_CDM
    select SM7225_ICP
    select SM7225_IFE
    select SM7225_OTHER
    select ST21NFC
    select QCOM_PKA
    select UNIMP'
device() { # directory symbol sources [selected symbols]
    add "$1/Kconfig" "config $2\$" "
config $2
    bool$(printf '\n    select %s' LIVE_PROPERTY ${4:-})"
    add "$1/meson.build" "CONFIG_$2'" \
        "system_ss.add(when: 'CONFIG_$2', if_true: files($3))"
}
device hw/char MSM_UARTDM "'msm_uartdm.c'"
device hw/char QCOM_GENI_UART "'qcom_geni_uart.c'"
device hw/display MSM_MDSS "'msm_mdss.c', 'msm_dsi_panel.c'"
device hw/display MSM_A3XX "'msm_a3xx.c', 'msm_a3xx_draw.c', 'msm_a3xx_shader.c', 'msm_a3xx_texture.c'"
add hw/display/Kconfig 'config MSM_A6XX$' '
config MSM_A6XX
    bool
    select LIVE_PROPERTY'
add hw/display/meson.build "CONFIG_MSM_A6XX'" "
if host_os == 'darwin'
  a6xx_metal_dep = dependency('appleframeworks', modules: ['Metal', 'Foundation'], required: false)
else
  a6xx_metal_dep = disabler()
endif
if a6xx_metal_dep.found()
  system_ss.add(when: 'CONFIG_MSM_A6XX', if_true: [
    files('msm_a6xx.c', 'msm_a6xx_gmu.c', 'msm_a6xx_draw.c',
          'msm_a6xx_shader.c', 'msm_a6xx_surface.c', 'msm_a6xx_texture.c',
          'msm_a6xx_metal.m'),
    a6xx_metal_dep,
    declare_dependency(compile_args: ['-DCONFIG_MSM_A6XX_METAL']),
  ])
elif host_os == 'linux' and cc.has_header('EGL/egl.h') and cc.has_header('GL/glcorearb.h')
  # The library itself is loaded when the phone starts
  system_ss.add(when: 'CONFIG_MSM_A6XX', if_true: [
    files('msm_a6xx.c', 'msm_a6xx_gmu.c', 'msm_a6xx_draw.c',
          'msm_a6xx_shader.c', 'msm_a6xx_surface.c', 'msm_a6xx_texture.c',
          'msm_a6xx_gl.c'),
    cc.find_library('dl', required: false),
    declare_dependency(compile_args: ['-DCONFIG_MSM_A6XX_GL']),
  ])
else
  system_ss.add(when: 'CONFIG_MSM_A6XX', if_true: files(
    'msm_a6xx.c', 'msm_a6xx_gmu.c', 'msm_a6xx_draw.c',
    'msm_a6xx_shader.c', 'msm_a6xx_surface.c', 'msm_a6xx_texture.c'))
endif"
device hw/dma QCOM_BAM "'qcom_bam.c'"
device hw/i2c MSM_QUP_I2C "'msm_qup_i2c.c'" I2C
device hw/i2c QCOM_CCI "'qcom_cci.c'" I2C
device hw/i2c QCOM_GENI_I2C "'qcom_geni_i2c.c'" I2C
device hw/input HX83112A "'hx83112a.c'" I2C
device hw/input FT6436 "'ft6436.c'" I2C
add hw/misc/Kconfig 'config LIVE_PROPERTY' '
config LIVE_PROPERTY
    bool'
add hw/misc/meson.build CONFIG_LIVE_PROPERTY \
    "system_ss.add(when: 'CONFIG_LIVE_PROPERTY', if_true: files('live_property.c'))"
device hw/misc IDLE_SKIPPER "'idle_skipper.c'"
device hw/misc SMB1360 "'smb1360.c'" I2C
device hw/misc WT88047_SENSORS "'wt88047_sensors.c'" I2C
device hw/misc MSM8916_REGS "'msm8916_regs.c'"
device hw/misc MSM8916_RPM "'msm8916_rpm.c'"
device hw/misc MSM_CE "'msm_ce.c'"
device hw/gpio SM6350_TLMM "'sm6350_tlmm.c'"
device hw/gpio MSM8916_TLMM "'msm8916_tlmm.c'"
device hw/misc QCOM_PDC "'qcom_pdc.c'"
device hw/misc QCOM_IPCC "'qcom_ipcc.c'"
device hw/misc QCOM_IPA "'qcom_ipa.c'"
device hw/misc QCOM_MODEM "'qcom_modem.c'"
device hw/net QCOM_WCN3990 "'qcom_wcn3990.c'"
device hw/misc QCOM_PKA "'qcom_pka.c'"
device hw/misc QCOM_PMIC_ARB "'qcom_pmic_arb.c'"
device hw/misc QCOM_RPMH "'qcom_rpmh.c'"
device hw/misc SM6350_GCC "'sm6350_gcc.c'"
device hw/misc ST21NFC "'st21nfc.c'" I2C
device hw/misc SM7225_CAMERA "'sm7225_camera.c'"
device hw/misc CAMERA_CHIP "'camera_chip.c'" I2C
device hw/misc PM8008 "'pm8008.c'" I2C
device hw/misc SM7225_ICP "'sm7225_icp.c'"
device hw/misc SM7225_CDM "'sm7225_cdm.c'"
device hw/misc SM7225_IFE "'sm7225_ife.c'"
device hw/misc SM7225_OTHER "'sm7225_other.c'"
device hw/misc MSM8916_GCC "'msm8916_gcc.c'"
device hw/misc MSM8916_MPM "'msm8916_mpm.c'"
device hw/misc MSM_SMMU "'msm_smmu.c'"
device hw/misc MSM_SPMI "'msm_spmi_arb.c', 'pm8916.c'"
device hw/ufs QCOM_UFS "'qcom_ufs.c'" UFS
add hw/ufs/meson.build "'rpmb.c'" \
    "system_ss.add(when: 'CONFIG_UFS', if_true: files('rpmb.c'))"
add hw/usb/Kconfig 'config USBIP_EXPORT' '
config USBIP_EXPORT
    bool'
add hw/usb/meson.build CONFIG_USBIP_EXPORT \
    "system_ss.add(when: 'CONFIG_USBIP_EXPORT', if_true: files('usbip_export.c'))"
device hw/usb MSM_CI_UDC "'msm_ci_udc.c'" USBIP_EXPORT
device hw/usb QCOM_DWC3_UDC "'qcom_dwc3_udc.c'" USBIP_EXPORT
device hw/sd MSM_SDHCI "'msm_sdhci.c'" SDHCI
# arm_common_ss is consumed at the end of this file, so insert before that
grep -q CONFIG_MSM8916 hw/arm/meson.build || python3 -c '
p = "hw/arm/meson.build"
s = open(p).read()
needle = "CONFIG_FSL_IMX8MM_EVK"
i = s.index("\n", s.index(needle)) + 1
ins = (
    "arm_common_ss.add(when: '\''CONFIG_MSM8916'\'', if_true: files('\''msm8916.c'\''))\n"
    "arm_common_ss.add(when: '\''CONFIG_MSM8916_BOARDS'\'', if_true: files('\''msm8916_boards.c'\''))\n"
    "arm_common_ss.add(when: '\''CONFIG_FAIRPHONE4'\'', if_true: files('\''fairphone4.c'\'', '\''qcom_aop.c'\''))\n"
)
open(p, "w").write(s[:i] + ins + s[i:])
'

# Optimised for this computer: the phone is slow enough as it is
mkdir -p "$build" && cd "$build"
[ -f build.ninja ] || ../configure --target-list=aarch64-softmmu --disable-docs \
    --disable-gtk --disable-sdl --disable-vnc --disable-werror \
    --disable-qom-cast-debug --enable-lto --extra-cflags=-march=native \
    -Doptimization=3
cpus=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
jobs=$(( cpus * 3 / 4 ))
[ "$jobs" -ge 1 ] || jobs=1
ninja -j "${JOBS:-$jobs}" qemu-system-aarch64 qemu-img
