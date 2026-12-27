# Fairphone 4: state, plan and limits

The goal is the same as for the Redmi 2: the phone's own software, unmodified, on a model of its hardware. **It is far from reached.** So far the phone's own firmware runs unmodified from XBL to ABL, the bootloader: the always-on processor's program, TrustZone, the hypervisor and UEFI all run, and ABL's Fastboot answers on USB and says that the phone is locked. ABL also starts the phone's own Recovery, whose menu can be used with the keys. Unmodified mainline Linux starts and uses the storage. Android itself does not start yet.

[C] means confirmed in the source named, [J] my judgement, [?] not known.

## What works

`-M fairphone4` in QEMU. `tests/fairphone4.py` checks single parts. `tests/fp4_linux.py` starts Linux 6.18.71 with the phone's own device tree from Linux on all 8 cores, which takes about 2 seconds; it finds two storage units and an `frp` partition, and reads and writes them. Neither needs firmware.

`tests/fp4_xbl.py` does: it starts the phone's unmodified XBL, which sets up the power chips, clocks and memory and then loads APDP, OEM_MISC, QTI_MISC, the always-on processor's program, TrustZone and its settings, the hypervisor and UEFI. XBL's log ends with "SBL1, End". Then TrustZone and the hypervisor start UEFI, which runs its drivers and lets TrustZone load Keymaster and other secure programs. Last, TrustZone checks ABL's signature and hash, and ABL prints its first line. All of it takes about 16 seconds, nearly all of it for memory training.

`tests/fp4_fastboot.py` goes on from there with volume-down held, and talks to the original Fastboot over USB: product `FP4`, `secure: yes`, `unlocked: no`, "Device unlocked: false". It refuses to erase, to write and to be unlocked. That is still so at the next start.

`tests/fp4_recovery.py` holds volume-up instead. The bootloader draws its logo, finds the signature of the Recovery good ("boot state: green") and starts its kernel, Qualcomm's Linux 4.19. The Recovery shows its robot; power and volume-up open the menu, and the volume keys move in it. The kernel's log shows that a finger arrives at the right place. The Recovery itself ignores fingers. All of it takes about 40 seconds.

| Part | State |
|---|---|
| Processors | 6 Cortex-A55 and 2 Cortex-A76 that say that they are Cortex-A77. The phone has Kryo 570 [C: sm7225.dtsi]; QEMU has no model of it |
| Interrupts, timers | GICv3, per-core timers, memory-mapped timers |
| Debug UART | Qualcomm's GENI engine, without DMA |
| Storage | QEMU's UFS controller with Qualcomm's registers and the PHY (`qcom_ufs.c`), several units, and the replay-protected memory (RPMB, `rpmb.c`) with its key, counter and signatures. The phone's Linux insists on the encryption engine, so it is announced, but it is not there: requests that ask for it fail. QEMU cannot save its state, so there are no savepoints |
| Clocks | The main clock controller (`sm6350_gcc.c`): gates, sources, PLLs and power domains report what software set. Those of the display, camera, video and GPU report the same (`sm7225_other.c`) |
| Always-on processor | A Cortex-M3 (`qcom_aop.c`) that runs the phone's own program. Requests for voltages, power levels and bus speeds do not go through it: `qcom_rpmh.c` accepts and remembers them |
| Signature checks | TrustZone checks the programs it loads with the crypto engine (`msm_ce.c`, now with SHA-384) and the accelerator for public keys (`qcom_pka.c`). The crypto engine also signs, with keys from the software or with the two in the chip, which are made up. The accelerator does what each function of its program is for, instead of running that program; its error codes are guesses |
| Boot ROM | A substitute (`firmware/pbl-fp4`), written for this project: it finds XBL on the storage, checks its hashes and starts it. It checks no signatures and tells XBL that secure boot is off. No USB download mode (EDL) |
| Memory controller | `sm7225_other.c` answers XBL's training as perfect memory would: any setting works. The memory itself needs no training |
| Memory protection, Pimem | The registers are accepted. Nothing is protected or encrypted, so TrustZone's memory is open to the rest of the chip |
| Fuses | "Programs must be signed", the hash of Fairphone's public certificate, and the numbers of maker and model, all as in the phone's programs. Further ones say that the phone left the factory. Software can blow fuses, but they are not kept when QEMU ends; the one that says that the RPMB has a key follows from whether it has one. Speed measurements of the processors are made up. The rest reads as zero, also the serial number |
| Power chips | The bus with its interrupts (`qcom_pmic_arb.c`), the identity of the four chips, a charged battery that never charges, whether a USB cable is plugged in, the power key and the two volume keys, and a clock that starts at 0; most other registers only store values |
| Pins | `sm6350_tlmm.c`: outputs, pull resistors and interrupts. The wake-up controller (`qcom_pdc.c`) passes interrupts on; nothing really sleeps |
| IOMMU | The Redmi 2's model, extended to 64-bit tables and more streams; also with a hypervisor's second stage. The storage, USB, the display and I2C are behind it |
| USB | Device mode of the DWC3 at high speed (`qcom_dwc3_udc.c`), exported over USB/IP as on the Redmi 2. No SuperSpeed, no host mode. Its version and the sizes of its buffers are guesses |
| Display | The Redmi 2's model of the display controller, extended to this one (`msm_mdss.c`): layers, blending and the video link to the panel. No compressed pixels (UBWC), no colour correction and no second screen. The Pixelworks chip between controller and panel is not there. Its driver complains in the log, and goes on |
| Touch | The controller in the panel (`hx83112a.c`), for one finger. The program inside is missing: no gestures, no self test and no update |
| I2C | Qualcomm's GENI engine (`qcom_geni_i2c.c`). Only the touch controller is connected; the amplifiers, the vibrator, the distance sensor and two chargers do not answer |
| SD card | The controller, without a card |
| Camera | The units report that their reset is done, which Linux waits for, and no more |
| Messages between processors | The interrupts (`qcom_ipcc.c`). Modem, audio and other processors do not run, so nobody answers |
| GPU, sensors | Addresses only; they read as zero |

Addresses and interrupts are from Linux's device trees [C: sm6350.dtsi, sm7225-fairphone-fp4.dts], registers from its drivers.

**Made up, because I know no source for it:** the contents of the command database (addresses, power levels, bus parameters; only the names are Linux's), the version of the UFS controller, the revisions of the power chips and the numbers of their peripherals on the bus, and the reset values of the clock controller. Linux accepts them. The phone's own firmware may expect others, and it brings its own command database.

**Found out from the firmware itself:** what the boot ROM hands over, how the memory controller trains, how the public key accelerator is used, what the units for memory protection look like, and which bits the programs wait for (`sm7225_other.c`). There is no public description. So the models are right for what this firmware does with them, and may be wrong elsewhere; names, purposes and sizes are partly guesses.

So XBL or Linux passing means that the parts behave as these programs expect, not that they are complete.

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
| "Locked" as the bootloader's own answer | The original ABL running, fuses of a phone that left the factory, and the RPMB | **Yes, works.** The state is in the RPMB, which only TrustZone can write |
| Verified boot in the locked state | Original, signed images; ABL checks them itself | **Yes, works** for the Recovery: with the original images ABL reports the state "green". Not tried yet for Android, whose images the test's disks lack |
| Refusal to flash while locked | The same | **Yes, works** for erasing, writing and unlocking |
| Secure boot from the first instruction | The boot ROM, which cannot be read out of the chip by normal means, and the key hash in its fuses | Partly. A substitute starts XBL and checks no signature; from TrustZone on, the original programs check theirs |
| The phone's identity: hardware keys, attestation, Play Integrity | Secrets that are in each chip and its key box | No, and not a goal: it would be a forged phone |
| Data encryption | Keys from TrustZone; the model can have made-up ones | Likely [J] |

The emulated phone would behave as locked, but it is not protected: whoever has its disk file can change it. FRP is modelled as the phone has it; this project is no tool to remove it from a real phone.

## Order of work

Each step ends with something to test. A step can fail, and then the later ones do too.

| # | Step | Done when |
|---|---|---|
| 1 | Processors, interrupts, timers, UART, UFS | **Done** |
| 2 | Clocks, pins, RPMh, command database, PMIC bus, UFS PHY | **Done:** mainline Linux starts and finds the storage |
| 3 | Boot ROM substitute, then XBL | **Done:** XBL writes its log (to memory, not to the UART) and loads the next images |
| 4 | TrustZone, hypervisor, always-on processor | **Done:** UEFI runs on top of them and starts ABL |
| 5 | USB device mode of DWC3 | **Done:** the original Fastboot answers and says that it is locked |
| 6 | IOMMU, display, touch, buttons | **Done:** the Recovery shows its screen and obeys the keys |
| 7 | Android without the GPU | ADB shell on the unmodified system |
| 8 | Adreno 619 | The system's own screen |

How the phone gets locked: nothing is set by hand. As a new phone in the factory, TrustZone finds that the RPMB has no key, derives one from the key in the chip, programs it and blows a fuse that says so. ABL then finds no saved state there and saves the default, which is "locked". This happens at each start, unless the RPMB is kept in a file: `-drive if=none,id=rpmb,format=raw,file=<image> -global qcom-ufs.rpmb=rpmb`, with an image of 4 MiB + 4 KiB of zeroes at first.

What is missing there: XBL still prints "Secure Boot: Off", perhaps because the boot ROM substitute says so. The test's disks have no Android to start. When ABL then gives up in the locked state, it waits for half a minute and ends, probably to switch the phone off, which is not modelled; so Fastboot needs the volume-down key, as on the real phone. Restarting and switching off are not modelled either, so these entries of the Recovery's menu end in a phone that stands still.

I found no project that runs this chip's firmware in an emulator. Step 8 is the largest: the Redmi 2's GPU model cannot be used for it. The modem, cameras, fingerprint reader and DSPs are not planned.

Speed is a second risk. The Redmi 2 already runs far slower than a real one here, and this phone's software is several times heavier [J]. Hardware virtualization cannot help, as a PC is not an Arm computer.
