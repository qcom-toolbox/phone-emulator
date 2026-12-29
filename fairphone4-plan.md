# Fairphone 4: state, plan and limits

The goal is the same as for the Redmi 2: the phone's own software, unmodified, on a model of its hardware. **Its own screen is reached:** Android 15 draws its setup assistant. The phone's own firmware runs unmodified from XBL to ABL, the bootloader: the always-on processor's program, TrustZone, the hypervisor and UEFI all run, and ABL's Fastboot answers on USB and says that the phone is locked. ABL also starts the phone's own Recovery, whose menu can be used with the keys. Unmodified mainline Linux starts and uses the storage. The phone's own Android 15 starts completely ("boot completed"), with its own graphics driver on a model of the Adreno 619. A start takes about 10 minutes on an Apple M4.

[C] means confirmed in the source named, [J] my judgement, [?] not known.

## What works

`-M fairphone4` in QEMU. `tests/fairphone4.py` checks single parts. `tests/fp4_linux.py` starts Linux 6.18.71 with the phone's own device tree from Linux on all 8 cores, which takes about 2 seconds; it finds two storage units and an `frp` partition, and reads and writes them. Neither needs firmware.

`tests/fp4_xbl.py` does: it starts the phone's unmodified XBL, which sets up the power chips, clocks and memory and then loads APDP, OEM_MISC, QTI_MISC, the always-on processor's program, TrustZone and its settings, the hypervisor and UEFI. XBL's log ends with "SBL1, End". Then TrustZone and the hypervisor start UEFI, which runs its drivers and lets TrustZone load Keymaster and other secure programs. Last, TrustZone checks ABL's signature and hash, and ABL prints its first line. All of it takes about 16 seconds, nearly all of it for memory training.

`tests/fp4_fastboot.py` goes on from there with volume-down held, and talks to the original Fastboot over USB: product `FP4`, `secure: yes`, `unlocked: no`, "Device unlocked: false". It refuses to erase, to write and to be unlocked. That is still so at the next start.

`tests/fp4_recovery.py` holds volume-up instead. The bootloader draws its logo, finds the signature of the Recovery good ("boot state: green") and starts its kernel, Qualcomm's Linux 4.19. The Recovery shows its robot; power and volume-up open the menu, and the volume keys move in it. The kernel's log shows that a finger arrives at the right place. The Recovery itself ignores fingers. All of it takes about 40 seconds.

`tests/fp4_android.py` starts Android itself. A factory system only offers ADB once its owner has allowed it on the screen, which needs the graphics processor. So the test makes the two settings in another way, one that the makers provide for: the `frp` partition is Fairphone's own that allows unlocking, `fastboot flashing unlock` is confirmed with the keys on the phone's own question, and `fastboot boot` starts the phone's own boot image once with Android's debugging files added (`fp4_debug_boot.py`), without writing it. In there ADB is root, and stores the settings and the computer's key. From then on the phone starts from its own partitions alone, and ADB gives the shell of an ordinary user. The test checks that the boot chain, the Recovery and the system are still the original ones, byte for byte.

What this does not show: the phone is unlocked then ("boot state: orange"). Locked, the same Android starts ("green"), but its ADB stays closed until somebody can use the screen. The first start compiles for about 6 minutes more than later ones. The audio, compute and modem processors are loaded, never answer, and are turned off again.

| Part | State |
|---|---|
| Processors | 6 Cortex-A55 and 2 Cortex-A76 that say that they are Cortex-A77. The phone has Kryo 570 [C: sm7225.dtsi]; QEMU has no model of it |
| Interrupts, timers | GICv3, per-core timers, memory-mapped timers. A core that TrustZone puts to sleep is woken by its interrupts, as by the real interrupt controller |
| The phone's clock | Can run slower than the real one: `-machine clock-divisor=4`, and later `qom-set /machine clock-divisor 1` in the monitor. Android's watchdog ends the system if a part of it does not answer for a minute, which happens here on a start at full clock |
| Debug UART | Qualcomm's GENI engine, without DMA |
| Storage | QEMU's UFS controller with Qualcomm's registers and the PHY (`qcom_ufs.c`), several units, and the replay-protected memory (RPMB, `rpmb.c`) with its key, counter and signatures. It encrypts and decrypts with the keys that TrustZone puts into the engine (AES-256-XTS). In which order the bytes of a key count is a guess: only a real phone's storage could show that, and none was compared. QEMU cannot save its state, so there are no savepoints |
| Clocks | The main clock controller (`sm6350_gcc.c`): gates, sources, PLLs and power domains report what software set. Those of the display, camera, video and GPU report the same (`sm7225_other.c`) |
| Always-on processor | A Cortex-M3 (`qcom_aop.c`) that runs the phone's own program. Requests for voltages, power levels and bus speeds do not go through it: `qcom_rpmh.c` accepts and remembers them |
| Signature checks | TrustZone checks the programs it loads with the crypto engine (`msm_ce.c`, now with SHA-384) and the accelerator for public keys (`qcom_pka.c`). The crypto engine also signs, with keys from the software or with the two in the chip, which are made up. The accelerator does what each function of its program is for, instead of running that program; its error codes are guesses |
| Boot ROM | A substitute (`firmware/pbl-fp4`), written for this project: it finds XBL on the storage, checks its hashes and starts it. It checks no signatures and tells XBL that secure boot is off. No USB download mode (EDL) |
| Memory controller | `sm7225_other.c` answers XBL's training as perfect memory would: any setting works. The memory itself needs no training |
| Memory protection, Pimem | The registers are accepted. Nothing is protected or encrypted, so TrustZone's memory is open to the rest of the chip |
| Fuses | "Programs must be signed", the hash of Fairphone's public certificate, and the numbers of maker and model, all as in the phone's programs. Further ones say that the phone left the factory. Software can blow fuses, but they are not kept when QEMU ends; the one that says that the RPMB has a key follows from whether it has one. Speed measurements of the processors are made up. The rest reads as zero, also the serial number |
| Power chips | The bus with its interrupts (`qcom_pmic_arb.c`), the identity of the four chips, a battery at 57% that never charges, with the voltages that its gauge remembers, whether a USB cable is plugged in, the power key and the two volume keys, and a clock that starts at 0; most other registers only store values. When TrustZone lets go of the line that keeps the power on, the phone restarts or goes off, as the first chip is set |
| Pins | `sm6350_tlmm.c`: outputs, pull resistors and interrupts. The wake-up controller (`qcom_pdc.c`) passes interrupts on; nothing really sleeps |
| IOMMU | The Redmi 2's model, extended to 64-bit tables and more streams; also with a hypervisor's second stage. The storage, USB, the display and I2C are behind it |
| USB | Device mode of the DWC3 at high speed (`qcom_dwc3_udc.c`), exported over USB/IP as on the Redmi 2. No SuperSpeed, no host mode. Its version and the sizes of its buffers are guesses |
| Display | The Redmi 2's model of the display controller, extended to this one (`msm_mdss.c`): layers, blending and the video link to the panel. No compressed pixels (UBWC), no colour correction and no second screen. The Pixelworks chip between controller and panel is not there. Its driver complains in the log, and goes on |
| Touch | The controller in the panel (`hx83112a.c`), for one finger. The program inside is missing: no gestures, no self test and no update |
| I2C | Qualcomm's GENI engine (`qcom_geni_i2c.c`). Only the touch controller is connected; the amplifiers, the vibrator, the distance sensor and two chargers do not answer |
| SD card | The controller, without a card |
| Camera | The units report that their reset is done, which Linux waits for, and no more. The camera's processor does not run, so Android finds no camera, and its camera service crashes and starts again without end |
| Messages between processors | The interrupts (`qcom_ipcc.c`). Modem, audio and other processors do not run, so nobody answers |
| Network accelerator (IPA) | TrustZone can load its program, which does not run. Its driver gives up |
| GPU | A model of the Adreno 619 in software (`msm_a6xx*.c`): the command processor in a thread of its own, the GPU's control processor as far as the driver talks to it (`msm_a6xx_gmu.c`), the driver's compiled shaders, textures, triangles, blending and the internal memory. No compression (UBWC): such pictures are stored plainly, and the display reads them that way. Several samples for each pixel and the video formats NV12 and YV12 work. No sorting into sections before drawing |
| Sensors | Addresses only; they read as zero |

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
| Verified boot in the locked state | Original, signed images; ABL checks them itself | **Yes, works** for the Recovery: with the original images ABL reports the state "green". The same for Android, tried by hand: it starts until its services run |
| Refusal to flash while locked | The same | **Yes, works** for erasing, writing and unlocking |
| Secure boot from the first instruction | The boot ROM, which cannot be read out of the chip by normal means, and the key hash in its fuses | Partly. A substitute starts XBL and checks no signature; from TrustZone on, the original programs check theirs |
| The phone's identity: hardware keys, attestation, Play Integrity | Secrets that are in each chip and its key box | No, and not a goal: it would be a forged phone |
| Data encryption | Keys from TrustZone, which derives them from the made-up key in the chip | **Yes, works:** Android sets up its encrypted data partition and finds it again at the next start |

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
| 7 | Android without the GPU | **Done:** ADB shell on the unmodified system, on an unlocked phone |
| 8 | Adreno 619 | **Reached:** the setup assistant is on the screen, without a graphics error in the log. Seen in each of the last four starts on a Mac (Apple M4), 5.5 to 6 minutes after switching on. A finger on the screen, the power key and switching off work in the app's window (`gui/fp4_app.pyw`). Its videos play, decoded by Android's own software |

How the phone gets locked: nothing is set by hand. As a new phone in the factory, TrustZone finds that the RPMB has no key, derives one from the key in the chip, programs it and blows a fuse that says so. ABL then finds no saved state there and saves the default, which is "locked". This happens at each start, unless the RPMB is kept in a file: `-drive if=none,id=rpmb,format=raw,file=<image> -global qcom-ufs.rpmb=rpmb`, with an image of 4 MiB + 4 KiB of zeroes at first.

What is missing there: XBL still prints "Secure Boot: Off", perhaps because the boot ROM substitute says so. The disks of the tests for Fastboot and the Recovery have no Android to start. When ABL then gives up in the locked state, it waits for half a minute and ends, probably to switch the phone off; so Fastboot needs the volume-down key, as on the real phone. Switching off is modelled since then and works from Android; restarting, and both from the Recovery's menu, have not been tried.

Causes found for starts of Android that did not succeed, all of them in the model: address translations and flushes between cores (patches 0023 to 0025), a watchdog that took the slow system for stuck (the slower clock), a battery gauge that said 0%, so that Android switched itself off, cores that TrustZone had put to sleep and that nobody woke, on a Mac a clock that went on while the computer slept, and a timer without its virtual half, which stopped the kernel when all cores were idle for the first time (patch 0031). For some minutes after "boot completed" Android is still busy; at full clock it then ends slow programs and starts them again without end, so the app keeps the clock slow until the phone is calm, about 11 minutes after switching on. The app also switches off Bluetooth and removes the NFC program for the phone's user: their chips are missing, and Android restarted both without end. The programs for the audio, sensor and compute processors still try again every 25 ms, which takes about a sixth of the phone's processor time after the start. How reliable starts are now has to be shown by more of them. `tests/fp4_android.py` has not passed completely yet: in its only full run everything passed but the check that ADB refuses a computer without the key, which has been rewritten and not run since.

Hardware virtualisation cannot run this phone on a Mac: TrustZone needs EL3 and Android has 32-bit programs, and Apple's processors (tested on an M4) offer neither to a virtual machine. All code is translated instead.

I found no project that runs this chip's firmware in an emulator. Step 8 is the largest: the Redmi 2's GPU model could not be used for it. The modem, cameras, fingerprint reader and DSPs are not planned.

Speed is a second risk. The Redmi 2 already runs far slower than a real one here, and this phone's software is several times heavier [J]. Hardware virtualization cannot help on a PC, which is not an Arm computer. On an Apple computer it could run Android's own code, but offers no TrustZone (EL3), which this phone's software needs all the time.
