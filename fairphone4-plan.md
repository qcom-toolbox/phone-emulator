# Fairphone 4: state, plan and limits

The goal is the same as for the Redmi 2: the phone's own software, unmodified, on a model of its hardware. **It is far from reached.** So far unmodified mainline Linux starts on the machine and uses its storage; none of the phone's own software runs.

[C] means confirmed in the source named, [J] my judgement, [?] not known.

## What works

`-M fairphone4` in QEMU. `tests/fairphone4.py` checks single parts. `tests/fp4_linux.py` starts Linux 6.18.71 with the phone's own device tree from Linux on all 8 cores, which takes about 2 seconds; it finds two storage units and an `frp` partition, and reads and writes them. Neither needs firmware.

| Part | State |
|---|---|
| Processors | 6 Cortex-A55 and 2 Cortex-A76. The phone has Kryo 570 [C: sm7225.dtsi]; QEMU has no model of it |
| Interrupts, timers | GICv3, per-core timers, memory-mapped timers |
| Debug UART | Qualcomm's GENI engine, without DMA |
| Storage | QEMU's UFS controller with Qualcomm's registers and the PHY (`qcom_ufs.c`), several units; the replay-protected unit exists. No encryption engine. QEMU cannot save its state, so there are no savepoints |
| Clocks | The main clock controller (`sm6350_gcc.c`): gates, sources, PLLs and power domains report what software set. Those of display, camera, video and GPU are missing |
| Always-on processor (RPMh) | `qcom_rpmh.c` accepts every request for voltages, power levels and bus speeds, and remembers it. Its firmware does not run |
| Power chips | The bus (`qcom_pmic_arb.c`) and the identity of the four chips; their registers only store values |
| Pins | `sm6350_tlmm.c`: outputs and pull resistors, no interrupts |
| IOMMU | The Redmi 2's model, extended to 64-bit tables; only the storage is behind it, and its interrupts are not connected |
| USB, display, GPU, SD card, sensors, wake-up controller, shared memory between processors | Addresses only; they read as zero |

Addresses and interrupts are from Linux's device trees [C: sm6350.dtsi, sm7225-fairphone-fp4.dts], registers from its drivers.

**Made up, because I know no source for it:** the contents of the command database (addresses, power levels, bus parameters; only the names are Linux's), the version of the UFS controller, the revisions of the power chips and the numbers of their peripherals on the bus, and the reset values of the clock controller. Linux accepts them. The phone's own firmware may expect others, and it brings its own command database.

Linux passing means that the parts behave as its drivers expect. It says little about XBL, which sets up much that Linux finds ready.

## What carries over from the Redmi 2

Little: the app's shell, the test tools, the USB link to ADB and Fastboot, and experience. The chip is six years newer, and every block between the processors and the outside is another one.

| | Redmi 2 | Fairphone 4 |
|---|---|---|
| Start | Boot ROM, SBL1, `aboot` | Boot ROM, XBL (UEFI), ABL [J] |
| Power and clocks | RPM processor | RPMh with an always-on processor [C: device tree] |
| Storage | eMMC | UFS |
| USB | ChipIdea | DWC3; QEMU has only its host half |
| GPU | Adreno 306 | Adreno 619 with its own control processor [C: device tree] |
| System | Android 4.4, 32 bits | Android 11 or later, 64 bits, verified partitions |

## Locked bootloader and FRP

These are the point of the request, so here is exactly what each needs.

| Wish | What it needs | Possible? |
|---|---|---|
| FRP partition | The original partition table and an `frp` partition, empty as from the factory. Android writes it once an account is added | Yes; plain storage |
| "Locked" as the bootloader's own answer | The original ABL running, and the state it reads: from a partition, replay-protected storage or TrustZone [?] | Likely, once ABL runs |
| Verified boot in the locked state | Original, signed images; ABL checks them itself | Likely, once ABL runs |
| Refusal to flash while locked | The same | Likely |
| Secure boot from the first instruction | The boot ROM, which cannot be read out of the chip by normal means, and the key hash in its fuses | No. A substitute starts XBL and checks nothing |
| The phone's identity: hardware keys, attestation, Play Integrity | Secrets that are in each chip and its key box | No, and not a goal: it would be a forged phone |
| Data encryption | Keys from TrustZone; the model can have made-up ones | Likely [J] |

The emulated phone would behave as locked, but it is not protected: whoever has its disk file can change it. FRP is modelled as the phone has it; this project is no tool to remove it from a real phone.

## Order of work

Each step ends with something to test. A step can fail, and then the later ones do too.

| # | Step | Done when |
|---|---|---|
| 1 | Processors, interrupts, timers, UART, UFS | **Done** |
| 2 | Clocks, pins, RPMh, command database, PMIC bus, UFS PHY | **Done:** mainline Linux starts and finds the storage |
| 3 | Boot ROM substitute, then XBL | XBL prints its log and loads the next images |
| 4 | TrustZone, hypervisor, always-on processor | They hand over to ABL |
| 5 | USB device mode of DWC3 | Original Fastboot answers and says "locked" |
| 6 | IOMMU, display, touch, buttons | Recovery shows its screen |
| 7 | Android without the GPU | ADB shell on the unmodified system |
| 8 | Adreno 619 | The system's own screen |

Steps 3 and 4 decide everything. XBL trains the memory and talks to blocks that nobody has documented in public, so it has to be found out from what it reads and writes. I found no project that runs this chip's firmware in an emulator. Step 8 is the largest: the Redmi 2's GPU model cannot be used for it. The modem, cameras, fingerprint reader and DSPs are not planned.

Speed is a second risk. The Redmi 2 already runs far slower than a real one here, and this phone's software is several times heavier [J]. Hardware virtualization cannot help, as a PC is not an Arm computer.
