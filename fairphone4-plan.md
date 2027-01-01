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
| The phone's clock | Can run slower than the real one: `-machine clock-divisor=4` (2 is enough on a PC with 16 cores), and later `qom-set /machine clock-divisor 1` in the monitor. Android's watchdog ends the system if a part of it does not answer for a minute, which happens here on a start at full clock |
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
| Display | The Redmi 2's model of the display controller, extended to this one (`msm_mdss.c`): layers (including pipes with two pictures each), blending and the video link to the panel. No compressed pixels (UBWC), no colour correction and no second screen. The Pixelworks chip between controller and panel is not there. Its driver complains in the log, and goes on |
| Touch | The controller in the panel (`hx83112a.c`), for one finger, with a queue so fast events are not lost. The program inside is missing: no gestures, no self test and no update |
| I2C | Qualcomm's GENI engine (`qcom_geni_i2c.c`). The touch controller and the NFC chip are connected; the amplifiers, the vibrator, the distance sensor and two chargers do not answer |
| NFC | The ST21NFC controller (`st21nfc.c`) on I2C: answers NCI 2.0 and HCI commands, can be switched on and off in Settings, and never sees a card or secure element |
| SD card | The controller, without a card |
| Camera | The control bus (`qcom_cci.c`), power chip (`pm8008.c`), sensors and EEPROMs (`camera_chip.c`), command reader (`sm7225_cdm.c`), picture front ends (`sm7225_ife.c`), processor (`sm7225_icp.c`), and reset/motion units (`sm7225_camera.c`). No sensor sends real pictures: Android finds the three cameras, the camera app opens, shows a black preview, switches between front and back, and saves black photos without crashing |
| Messages between processors | The interrupts (`qcom_ipcc.c`), shared memory (SMEM), SMP2P, GLINK-SMEM and QRTR. Audio and compute DSPs do not run, while the virtual modem (`qcom_modem.c`) and virtual Wi-Fi (`qcom_wcn3990.c`) answer over GLINK-SMEM / QRTR / QMI |
| Virtual cellular modem | `qcom_modem.c`: emulates Qualcomm SMEM, SMP2P, GLINK-SMEM, QRTR and QMI services (DMS, UIM, NAS, WDS, WMS, VOICE, PBM) with an official 3GPP/GSMA test IMEI (`004999010640000`, never a real device identity) and a 3GPP test LTE cell tower (PLMN `001-01`, `"Test PLMN 1-1"`, -85 dBm / 4 bars). Unmodified Android 15 registers on LTE and telephony-dependent apps (including My Fairphone) run without crashing. No real radio or cellular data traffic is carried |
| Network accelerator (IPA / GSI) | `qcom_ipa.c`: TrustZone loads the IPA firmware and the kernel's IPA v4.5 / GSI v2.5 driver completes `ipa3_post_init()` and processes APPS->IPA GSI immediate commands (such as `ipa_wdi_reg_intf` header commits) via GSI channel/event rings without hanging |
| Wi-Fi (WCN3990) | `qcom_wcn3990.c`: emulates the Qualcomm WCN3990 SNOC Wi-Fi subsystem over QMI WLFW (`0x45`), 64-bit Copy Engines (CE0–CE11), HTC, WMI TLV and HTT fastpath data rings, exposing a single open virtual AP (`"Fairphone Wi-Fi"`, BSSID `02:00:46:50:04:ff`, channel 6 / 2437 MHz) bridged to QEMU's `libslirp` user-mode NAT (`-netdev user,id=wifi0 -global qcom-wcn3990.netdev=wifi0`). Unmodified Android 15 scans, associates, obtains IPv4 (`10.0.2.15/24`) and IPv6 addresses via DHCP/SLAAC, and shares the host's internet connection |
| GPU | A model of the Adreno 619 (`msm_a6xx*.c`): the command processor in a thread of its own, the GPU's control processor as far as the driver talks to it (`msm_a6xx_gmu.c`), the driver's compiled shaders, textures, triangles, blending and the internal memory. On macOS, `msm_a6xx_metal.m` automatically accelerates fragment shaders (compiling Adreno `ir3` bytecode to Metal Shading Language), rasterization, GMEM tile clears/resolves, GPU-packed 256-byte macro-tiled writeback, and `CP_BLIT` on the Mac's GPU via Apple Metal (`FP4_METAL=0` forces the portable software renderer). On Linux, also in WSL, `msm_a6xx_gl.c` does the same with OpenGL 4.5 and GLSL (`FP4_GL=0` for software); what it cannot draw exactly, such as alpha tests and raster operations, goes to the software renderer. No compression (UBWC): such pictures are stored plainly, and the display reads them that way. Several samples for each pixel and the video formats NV12 (including `NV12_4R`) and YV12 work. Shaders get a pixel's place as an integer in sixteenths, as the compiled ones expect. No sorting into sections before drawing |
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
| 8 | Adreno 619 | **Reached:** Android 15 draws its setup assistant, home screen, settings, camera and apps without graphics errors. In the app (`gui/fp4_app.pyw`), the phone renders inside a real Fairphone 4 frame with right-edge keys, exposes ADB (`127.0.0.1:8937`) and Fastboot (`tcp:127.0.0.1:8938`) via the **`>_`** connection window, boots or restarts into Android, Fastboot or Recovery, and toggles between simulated touchscreen and a real Android HID mouse & keyboard (`gui/fp4_hid.c` over `/dev/uhid`). One-command setup is provided by `gui/setup_fp4_mac.sh` and `gui/setup_fp4_linux.sh` |

How the phone gets locked: nothing is set by hand. As a new phone in the factory, TrustZone finds that the RPMB has no key, derives one from the key in the chip, programs it and blows a fuse that says so. ABL then finds no saved state there and saves the default, which is "locked". This happens at each start, unless the RPMB is kept in a file: `-drive if=none,id=rpmb,format=raw,file=<image> -global qcom-ufs.rpmb=rpmb`, with an image of 4 MiB + 4 KiB of zeroes at first.

What is missing there: XBL still prints "Secure Boot: Off", perhaps because the boot ROM substitute says so. The disks of the tests for Fastboot and the Recovery have no Android to start. When ABL then gives up in the locked state, it waits for half a minute and ends, probably to switch the phone off; so Fastboot needs the volume-down key, as on the real phone. Switching off is modelled since then and works from Android; restarting from Android too, since patch 0034 (before it, the UEFI sometimes hung, as its new translation table had old data in it). Both from the Recovery's menu have not been tried.

Causes found for starts of Android that did not succeed, all of them in the model: address translations and flushes between cores (patches 0023 to 0025), a watchdog that took the slow system for stuck (the slower clock), a battery gauge that said 0%, so that Android switched itself off, cores that TrustZone had put to sleep and that nobody woke, on a Mac a clock that went on while the computer slept, and a timer without its virtual half, which stopped the kernel when all cores were idle for the first time (patch 0031). For some minutes after "boot completed" Android is still busy; at full clock it then ends slow programs and starts them again without end, so the app keeps the clock slow until the phone is calm, about 11 minutes after switching on. The app also switches off Bluetooth (whose chip is missing, so Android restarted it without end) and restores the NFC program if an older version of the app had removed it. The programs for the audio, sensor and compute processors still try again every 25 ms, which takes about a sixth of the phone's processor time after the start. How reliable starts are now has to be shown by more of them. `tests/fp4_android.py` has not passed completely yet: in its only full run everything passed but the check that ADB refuses a computer without the key, which has been rewritten and not run since.

Hardware virtualisation alone cannot run this phone on a Mac: TrustZone needs EL3 and Android has 32-bit programs, and Apple's processors (tested on an M4) offer neither to a virtual machine. By default all code is translated instead.

**The Mac's own processor (M3 or later):** `FP4_M4=1` runs the 64-bit code of Linux and its programs on the Mac's own processor and translates only the rest: the firmware, TrustZone and 32-bit programs (`target/arm/hvf/m4.c`, `tests/m4test.py`). Android starts completely with it. Measured on an M4 from switching on to "boot completed", with the same disks: 86 and 108 s, instead of 361 s for one start in software and more than 469 s for another (with the slower clock that the app uses there). Opening the settings takes about 1 s, a SHA-256 of 100 MB 0.7 s instead of 35 s. It has been restarted 4 times and then used by a script for 7 minutes; camera and NFC have since been modelled too, so their services no longer crash-loop. It needs `clock-divisor=1`. The app (`gui/fp4_app.pyw`) uses it where the Mac can; its menu "Speed" and `FP4_M4=0` in the environment choose software only, and it goes over to that by itself if the emulator crashes while Android starts. In the app, with a phone that is set up, Android has started after 115 to 158 s, in software after 404 s. With the software GPU alone, scrolling gave about 2 pictures a second; with the Apple Metal GPU backend (`msm_a6xx_metal.m`, enabled automatically on macOS with `FP4_METAL=0` to disable), Settings scrolling on an M4 improves from 4,650 ms median frame time (6 frames across 4 swipes) to 150 ms (52 frames across 4 swipes, ~31× faster median frame time, ~25–30 ms/frame spent in GPU work). How the M4 CPU bridge works: Linux's return to a 32-bit program is replaced in memory by a call, after which TCG goes on; TCG compares pages of code with what they were, as it does not see the hardware write; a helper at EL2 executes TLBI instructions and waits for the cores that TCG runs at the time. Registers that the M4 lacks (performance counters, error records) are replaced in Linux's code by calls. The M4's counter runs at 24 MHz, not 19.2: the device tree in memory is corrected, or the phone's clock would be 25% fast.

I found no project that runs this chip's firmware in an emulator. Step 8 is the largest: the Redmi 2's GPU model could not be used for it. The fingerprint reader, Bluetooth and audio/compute DSPs are not modelled (cellular modem and Wi-Fi are emulated at the QMI/WMI/HTT protocol boundary in `qcom_modem.c` and `qcom_wcn3990.c` rather than running Hexagon DSP firmware).

Speed is a second risk. The Redmi 2 already runs far slower than a real one here, and this phone's software is several times heavier [J]. Hardware virtualization cannot help on a PC, which is not an Arm computer. On an Apple computer it can run Android's own 64-bit code, while TrustZone (EL3) is translated: see the experiment above.
