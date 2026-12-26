# Hardware-level emulation of a 2014-era Android phone in QEMU

Research date: 2026-12-23. QEMU facts come from the source tree at commit `096b0687e608` (version 11.2.50).

How claims are marked:

- **[C]** Confirmed: I read it in source code, a device tree or a primary page.
- **[S]** Reported by a search result or third party; I did not open the original.
- **[J]** My engineering judgement or background knowledge. Test it before relying on it.

## 1. Recommendation

**Emulate the Xiaomi Redmi 2 (`wt88047`, Snapdragon 410 / MSM8916). Use the DragonBoard 410c (APQ8016E, the same SoC family) as the reference board.**

- **No QEMU machine exists for it, or for any other Qualcomm phone I looked for.** This is a new machine model, not a configuration job.
- **It wins on documentation.** It is the only candidate for which I found a public register-level manual for the SoC, plus open implementations of nearly every non-GPU, non-modem boot component.
- **Date caveat:** it was released in January 2015 [C]. That fits your 2013-2015 SoC window, but it is not strictly a 2014 phone. The SoC itself dates from 2014 [S].
- **If "sold in 2014" is mandatory:** the Huawei Ascend G7 uses the same SoC and has a mainline device tree and lk2nd support [C]. I believe it launched in late 2014 [J]. Its ROM and TWRP ecosystem is weaker, but almost all the SoC work would carry over.

### What is realistic

| Goal | Outlook |
|---|---|
| Original bootloader and its Fastboot mode | Realistic |
| Original partition layout, flashing individual partitions | Realistic |
| Unmodified TWRP, installing an unmodified ROM ZIP | Realistic; needs USB, storage, display, touch, TrustZone and RPM behaviour |
| Unmodified Android reaching its home screen | Hard; needs an Adreno 306 model that does not exist |
| Working cellular, Wi-Fi, camera, DRM | Not a sensible goal; aim for "fails the way absent hardware fails" |
| Running the original mask boot ROM | Unproven; I found no public MSM8916 boot ROM dump |

"1:1" is therefore achievable for the *flashing and boot workflow*, but not for the whole phone.

## 2. Candidate comparison

| | Redmi 2 | Moto G 2015 | Nexus 5 | Moto G 2014 | Galaxy S5 | Android One gen 1 | Galaxy S3 |
|---|---|---|---|---|---|---|---|
| Codename | wt88047 | osprey | hammerhead | titan | klte | sprout | i9300 |
| Release | 2015-01 [C] | 2015-07 [C] | 2013-10 [C] | 2014-06 [C] | 2014-04 [C] | 2014 [J] | 2012-05 [C] |
| SoC | MSM8916 | MSM8916 | MSM8974 | MSM8226 | MSM8974AC | MT6582 | Exynos 4412 |
| CPU | 4x A53 | 4x A53 | 4x Krait | 4x A7 | 4x Krait | 4x A7 | 4x A9 |
| CPU model in QEMU | Yes [C] | Yes [C] | **No Krait** [C] | Yes [C] | **No Krait** [C] | Yes [C] | Yes [C] |
| SoC complexity | Moderate | Moderate | High | Moderate | High | Moderate | Moderate |
| Public SoC manual | **Yes** [C] | **Yes** [C] | None found | None found | None found | None found | Partial, for the related 4210 [S] |
| Mainline device tree | Yes [C] | Yes [C] | Yes [C] | Yes [C] | Yes [C] | Not checked | Not checked |
| QEMU SoC support | None | None | None | None | None | None | Related Exynos 4210 [C] |
| Stock Fastboot | Yes [C] | Yes [J] | Yes [J] | Yes [J] | No, Odin mode [S] | Yes [J] | No, Odin mode [S] |
| LineageOS versions [C] | 14.1-17.1 | 14.1, 17.1 | 14.1 | 14.1 | 14.1-18.1 | Not checked | 14.1 |
| Difficulty | **Lowest overall** | Low-medium | High | Medium-high | High | High | Medium, wrong boot mode |

Why the others lose:

- **Nexus 5 and Galaxy S5:** Krait is a Qualcomm-designed core with no QEMU model. Substituting a Cortex-A15 may work [J], but early boot code touches implementation-specific registers. The GPU and SoC are also larger.
- **Moto G 2014:** the best alternative among your three. The CPU is fine, but I found no public register manual.
- **Moto G 2015:** technically almost tied, as it has the same SoC. It is later, and Motorola's bootloader is more customised [J].
- **Android One:** I found no emulation project or official datasheet for MT6582.
- **Galaxy S3:** the closest to existing QEMU code, but Samsung uses Download/Odin mode, so it cannot meet your Fastboot requirement.

## 3. Why MSM8916 is the best base

| Resource | What it gives you | Status |
|---|---|---|
| APQ8016E Technical Reference Manual, rev D | Register maps for core SoC blocks | [C] exists; I did not read it |
| [Qualcomm Little Kernel source](https://git.codelinaro.org/clo/la/kernel/lk) | Origin of the `aboot` bootloader | [C] |
| [lk2nd](https://github.com/msm8916-mainline/lk2nd) | Buildable LK fork supporting wt88047 | [C] |
| [Trusted Firmware-A MSM8916 port](https://github.com/TrustedFirmware-A/trusted-firmware-a/blob/master/docs/plat/qti/msm8916.rst) | Fully open replacement for the `tz` stage | [C] |
| [qhypstub](https://github.com/msm8916-mainline/qhypstub) | Open `hyp` replacement; documents the boot handoff | [C] |
| [qtestsign](https://github.com/msm8916-mainline/qtestsign) | Wraps test firmware in Qualcomm's image format | [C] |
| [U-Boot for DragonBoard 410c](https://github.com/u-boot/u-boot/blob/master/doc/board/qualcomm/dragonboard410c.rst) | Independent bootloader to test the model | [C] |
| [Mainline msm8916.dtsi](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8916.dtsi) | Address and interrupt map | [C] |
| [Mainline wt88047 device tree](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/msm8916-wingtech-wt88047.dts) | Board wiring, sensors, touch, buttons | [C] |
| [LineageOS wt88047 kernel](https://github.com/LineageOS/android_kernel_wingtech_msm8916) | Downstream 3.10 kernel | [C] |
| [LineageOS device tree](https://github.com/LineageOS/android_device_wingtech_wt88047) | Partition sizes, fstab, build configuration | [C] |

**Gap:** I found no Redmi 2 branch in [Xiaomi's kernel repository](https://github.com/MiCode/Xiaomi_Kernel_OpenSource) (275 branches checked by name). The available kernel is the community one, so the stock kernel must be treated as a binary.

## 4. Existing emulation work

I searched GitHub and the web and found **no public QEMU machine for MSM8916, MSM8226, MSM8974 or MSM8960**. A search cannot prove that none exists.

| Project | Relevance | Limits |
|---|---|---|
| [frederic/qemu-exynos-bootrom](https://github.com/frederic/qemu-exynos-bootrom) ([write-up](https://fredericb.info/2018/03/emulating-exynos-4210-bootrom-in-qemu.html)) | Real Galaxy S2 boot ROM, fuses and first bootloader in QEMU | Exynos only |
| [BootWeaver](https://github.com/hyu-sslab/bootweaver) | Runs original phone bootloaders through early kernel; records each bypass | Exynos and MediaTek only; new, no Qualcomm |
| [39C3 talk: Qualcomm GPU emulation](https://media.ccc.de/v/39c3-build-a-fake-phone-find-real-bugs-qualcomm-gpu-emulation-and-fuzzing-with-libafl-qemu) | Custom Qualcomm board, 10+ devices, *partial* recent Adreno | I found no source release; built for fuzzing, not display |
| [devos50/qemu-ios](https://github.com/devos50/qemu-ios) | Best precedent: a consumer device's real firmware in QEMU, including a USB OTG model | Apple hardware |
| [qemu-ipod-classic](https://github.com/davidmonterocrespo24/qemu-ipod-classic) | Real firmware unpatched, boot ROM state recreated by hand | Apple/PortalPlayer hardware |

BootWeaver's bypass log is worth copying: record every deviation from real hardware.

## 5. Hardware analysis

Boot chain, from the TF-A and qhypstub documentation [C]:

```
Boot ROM (PBL) -> SBL1 (AArch32) -> TZ (AArch64, EL3) -> HYP (EL2) -> aboot (AArch32, EL1) -> Linux
```

Addresses are from `msm8916.dtsi` and LK's `iomap.h` [C]. Work: S = small, M = medium, L = large, XL = research project.

| Block | Address | In QEMU today | Work |
|---|---|---|---|
| 4x Cortex-A53 | n/a | Yes (`cortex-a53`) | **M**: see blocker below |
| GICv2-compatible QGIC2 | 0x0B000000 | `arm_gic` should fit | S |
| Memory-mapped QTimer | 0x0B020000 | **`hw/timer/qct-qtimer.c`** | S |
| Memory controller (BIMC) | 0x00400000 | No | M; SBL1 DDR training must see plausible results |
| Clock controller (GCC), A53 PLL | 0x01800000, 0x0B016000 | No | M |
| GPIO / pinmux (TLMM) | 0x01000000 | No | M |
| Debug UART (UARTDM 1.4) | 0x078AF000, 0x078B0000 | No | S; do this first |
| eMMC / SD hosts (SDHCI + vendor registers) | 0x07824900, 0x07864900 | Generic SDHCI; eMMC with boot partitions and RPMB | M |
| USB (ChipIdea) | 0x078D9000 | `chipidea.c` is EHCI **host** code; no device mode | **L** |
| PMIC PM8916 over SPMI | 0x0200F000 | No | M; power key, Volume Down, reboot reason, battery |
| Fuses (QFPROM) | 0x0005C000 | No | S |
| Shared memory, mutexes, mailbox | 0x86300000, 0x01905000, 0x0B011000 | No | M |
| Resource Power Manager (RPM) | separate core | Mixed-CPU precedent: `aspeed_ast27x0-fc.c` | L |
| CPU power control (ACC/SAW2) | 0x0B088000 up | No | M; needed for secondary cores |
| Crypto engine + BAM DMA | 0x0073A000, 0x00704000 | No | M; image verification |
| Display (MDP5, DSI, PHY) + panel | 0x01A00000 | No | L; basic framebuffer first |
| Touch, sensors (I2C/QUP) | 0x078B5000 up | No | M; touch essential |
| IOMMU (msm-iommu-v1) | 0x01EF0000, 0x01F08000 | No; QEMU has only SMMUv3 | M |
| GPU, Adreno 306 | 0x01C00000 | No | **XL** |
| Video (Venus), camera, audio | 0x01D00000, 0x01B0AC00, 0x07702000 | No | Stub first |
| Modem (Hexagon) | 0x04080000 | Hexagon v65+ system emulation | XL; stub. This modem's core is older than v65 [J] |
| Wi-Fi/Bluetooth (Pronto) | 0x0A204000 | No | XL; stub |

### Blocker in the QEMU CPU core

The stock chain switches from 32-bit SBL1 to 64-bit TZ with a CPU **warm reset** [C]. QEMU ignores writes to the register that requests this. A comment near [`target/arm/helper.c:7119`](https://gitlab.com/qemu-project/qemu/-/blob/096b0687e608/target/arm/helper.c#L7119) says so, and `RMR`/`RMR_EL3` are defined as constants [C].

You must therefore implement the `RMR` warm reset with a register-width change before the original SBL1-to-TZ handoff can work.

### Three hard parts

**Boot ROM.** Start with a high-level substitute: read the GPT, load SBL1, build the data structure SBL1 expects, and jump. The structure's layout must be recovered from SBL1 [J].

**RPM.** It owns regulators and some clocks, and Linux talks to it over shared memory. Model the message protocol first. Running the real RPM firmware on an emulated Cortex-M3 can come later.

**GPU.** Fastboot does not need it, and TWRP normally draws in software [J]. Stock Android uses Qualcomm's closed OpenGL driver, so an unmodified system needs a GPU that executes Adreno command streams and shaders. [Mesa's a3xx register database](https://gitlab.freedesktop.org/mesa/mesa/-/blob/main/src/freedreno/registers/adreno/a3xx.xml) documents the interface [C]. Swapping in a software renderer would modify the ROM and break your rule.

## 6. Partitions and flashing

- Reported eMMC order: `sbl1` p2, `aboot` p4, `rpm` p6, `tz` p8, `hyp` p10, with backup copies [S]. Take the real layout from `gpt_both0.bin` in the stock package.
- Stock flashing scripts reportedly write `tz`, `sbl1`, `rpm`, `aboot`, `hyp` and then the backups [S].
- **There is no original `vendor` partition.** LineageOS mounts the `oem` partition as `/vendor` [C].
- Do not mix firmware generations. LineageOS requires newer firmware if you come from KitKat MIUI [C]. Choose one stock build as the reference.
- Unlock state lives on the emulated storage [J], so it can be tested without a real device.

### USB to the host

```
fastboot/adb <-> host USB stack <-> USB/IP <-> [new exporter in QEMU] <-> [new ChipIdea device model] <-> original aboot
```

- `hw/usb/aspeed-udc.c` is a merged QEMU model of a USB *device* controller [C]. Copy its structure.
- It attaches to a USB bus **inside** QEMU [C], so exposing the phone to the host needs a new exporter. USB/IP is my preferred transport.
- On Windows, run the USB/IP client in WSL2 and use Linux `fastboot`/`adb` there. [usbipd-win](https://github.com/dorssel/usbipd-win) shares Windows devices *outwards*, the opposite direction. Native Windows flashing tools would also need a Windows USB/IP client driver.

## 7. Roadmap

**Status (2026-12-24): milestones 1 to 8 are done, 8 with limits: `adb shell` works on the original MIUI, but Android is slow. 9 is done with limits too: the original driver draws MIUI's home screen through the emulated GPU, checked by eye only.** `msm8916-qemu/README.md` lists every known deviation from the real phone.

Two findings change the plan above. The Redmi 2's firmware is 32-bit throughout, so the `RMR` reset is not needed. The boot ROM is a substitute and stays one, because the original cannot be obtained.

**Your order needs one change: USB must move from step 9 to before TWRP.** Fastboot is a USB protocol, so nothing can be flashed through the original bootloader without it.

| # | Milestone | Build | Done when |
|---|---|---|---|
| 0 | Reference setup | One fixed stock firmware set; bypass log; ideally a DragonBoard 410c | Every image is identified and hashed |
| 1 | SoC skeleton | `msm8916` SoC and `dragonboard410c` machine: CPU, RAM, GIC, QTimer, UART; log unknown accesses | Test code prints over UART |
| 2 | Source-built LK | GCC, TLMM, SPMI/PM8916, SDHCI/eMMC, shared memory, minimal secure-call stub | LK reads the GPT and enters its Fastboot loop |
| 3 | USB | ChipIdea device mode and USB/IP exporter | Host `fastboot getvar all` and `flash` work |
| 4 | Stock `aboot` | `wt88047` board, buttons, panel, crypto | The unmodified binary shows its Fastboot screen and accepts a flash |
| 5 | Full original chain | `RMR` reset, boot ROM substitute, fuses, DDR behaviour, RPM | Power-on runs stock SBL1, TZ, HYP and `aboot` with no skipped stage |
| 6 | Recovery and TWRP | MDP5/DSI, touch, ADB over the same USB model | Unmodified TWRP is flashed, displays and responds |
| 7 | ROM installation | Complete eMMC behaviour, RTC, secondary cores | Unmodified ZIP installs; partitions match expected hashes |
| 8 | Android userspace | IOMMU, sensors, audio stub, modem/Wi-Fi failure behaviour | `adb shell` works on the original system |
| 9 | Android UI | Adreno 306: command processor, then shaders, then rendering | Original home screen renders |

Milestones 2-4 start from source-built code because it has symbols and can be instrumented. Only then does the same hardware model face closed binaries. Milestone 5 can run in parallel with 6.

### Decision points

- **After milestone 3:** if LK, Fastboot and storage are not solid, stop and reassess. Everything later depends on them.
- **During milestone 5:** if SBL1's DDR training or boot ROM interface resists analysis, start at `aboot` and log it as a known deviation.
- **Before milestone 9:** treat the GPU as a separate project. Stopping at milestone 8 still delivers the bootloader, recovery and flashing workflow.

### Verification

- Boot the same model with LK, U-Boot, TF-A, mainline Linux and the stock kernel. A device that satisfies only one of them is probably wrong.
- Compare register traces with a physical DragonBoard wherever possible.
- Never count "Linux boots" as success; use the criteria above.

## 8. Legal and practical notes

- Stock firmware, TZ, RPM and GPU binaries are proprietary. Keep them out of the repository and have users supply their own.
- QEMU is GPL-2.0, so distributed device models must be compatible.
- QEMU translates ARM code in software on x86-64, so expect it to run slower than real time. Host virtualization cannot accelerate it.

## 9. Not verified

- I did not open the reference manual PDF, download or inspect firmware, or run any code.
- The postmarketOS wiki blocked automated access, so its secure-boot notes are not included.
- I do not know whether the retail Redmi 2 enforces firmware secure boot. This affects the fuse values you model.
- I did not confirm the stock `aboot` version or how far Xiaomi changed it from public LK source.
