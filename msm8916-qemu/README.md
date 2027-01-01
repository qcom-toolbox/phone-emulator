# Xiaomi Redmi 2 (MSM8916) for QEMU

A hardware model of a real phone for QEMU, and an app around it. It contains no software of the phone.

> **No firmware here.** The phone's firmware, recovery and systems belong to their makers. They are not part of this repository, and it does not say where to get them. Please do not ask for them or post links to them in issues. Without the firmware of this phone the emulated phone does not start; the tests that need none are marked below.
>
> This is an independent project, not connected with or approved by Xiaomi, Fairphone, Qualcomm, Google or the TWRP and LineageOS projects. Product names only say what is emulated.

Three machines: `wt88047` (Xiaomi Redmi 2), `dragonboard410c` (the reference board, for code built from source) and `fairphone4` (Fairphone 4, SM7225; see [Fairphone 4](#fairphone-4) below and [its plan](../fairphone4-plan.md)).

The Redmi 2 starts from a substitute for its boot ROM and then runs Xiaomi's own SBL1, TrustZone, hypervisor, RPM firmware and `aboot`, unmodified. Fastboot is reachable from a PC over USB. An unmodified TWRP can be flashed, shows its interface, reacts to touch and answers ADB.

An unmodified LineageOS 14.1 ZIP installs through TWRP. Afterwards the boot partition is identical to the ZIP's, and so are all 158,487 blocks of the system partition except five to seven, depending on the run: the superblock, a group descriptor and journal blocks. The ZIP's own script changes those when it mounts the partition for writing.

The original graphics driver draws through the emulated Adreno 306: its own command streams and compiled shaders run, and nothing in the ROM is replaced. MIUI's setup assistant can be completed by touch (its terms of service have to be accepted), and the original lock screen and home screen appear. These, the dialer, calculator, calendar and settings look right by eye. They have not been compared with a real phone.

Xiaomi's original Android 4.4.4 answers `adb shell` 24 to 40 seconds after power-on, once USB debugging has been enabled (see below).

- **First start:** about 15 minutes (922 and 838 s in the last two runs of `tests/android.py --full`), because Android optimises every app. An older build once took 24 minutes beside other emulated phones, and `system_server` then crashed: Android's 10-second limit on a finalizer ran out during a 19-second stall. The cause of the stall was not found, so it may come back.
- **Next start:** 2 to 2.5 minutes until the lock screen appears: 122, 126 and 122 s in three starts, where the version before took 230 s, and 143 s with a phone in use, which took 346 s before (Ryzen 9 5950X). This is with the app or the browser interface, which skip idle time; see deviation 36.
- **Android's keystore does not work:** it cannot load its program for TrustZone and is started again every 5 seconds. Android refuses it `/firmware/image/keymaste.mdt`, which is there; before that, `qseecomd` fails to set up the eMMC's RPMB. How the two are connected is not known. Expect trouble with what keeps keys there, such as certificates for VPN and Wi-Fi.
- **ADB once stayed away:** in one run of `tests/android.py --full`, no ADB came within 180 seconds of power-on. The cause was not found. It did not happen again in more than 77 later starts.

**What it cannot do yet:**

- Android is slow. In some starts it reports that a process is not responding while it starts; "Wait" is the right answer. In one start on a busy computer Android restarted itself: loading its click sounds took longer than its limit, and `system_server` then aborted on a sound player it had already thrown away. Save the phone once it has settled to avoid this phase. The wallpaper can appear some seconds after the icons.
- It is slower than the real phone. While something moves, the window gets about 20 to 28 pictures per second (the median of short runs with settings, home screen and swipes on a Ryzen 9 5950X); the display itself runs at 60. The limit is the translation of the phone's ARM code, not the graphics.
- Android can restart by itself. Its Linux 3.10 has a race in `tick_do_broadcast()` when a core is switched off while its timer is due, which Linux fixed later ("tick: Make oneshot broadcast robust vs. CPU offlining"). An earlier build crashed there in 2 of 3 runs of up to 14 minutes, but in none of 2 later ones of 13 minutes. It drew the pictures in QEMU's main loop and so delivered timer interrupts late, which probably made the race more likely; delaying them on purpose did not bring the crash back. Pictures now have a thread of their own, and delays over 10 ms are about ten times rarer. The race is still in the kernel. The same race could also freeze the phone for good: the late timer signal kept the core from ever going to sleep, while another core waited for that. The emulator now lets this pass. A phone that was saved while frozen this way goes on after loading, but Android notices the gap and restarts its interface, which takes some minutes.
- There is no modem, Wi-Fi, sound or camera. Android's drivers give up on Wi-Fi and keep retrying the modem.
- LineageOS installs and its services start, but a complete start has not been seen. Android stops compiling its boot image after 9.5 minutes, which is not enough here, and continues without it, very slowly.


## Build and test

Everything runs in WSL/Linux. Requirements: QEMU's usual build dependencies, `gcc-aarch64-linux-gnu`, `gcc-arm-linux-gnueabihf`, `gcc-arm-none-eabi`, `gdisk`; for the tests with real tools also `fastboot` and `adb`.

```
bash build.sh               # QEMU pinned to commit 096b0687e608, in ~/msm8916-qemu/qemu
bash tests/build-lk.sh      # Little Kernel, prints the path of lk.bin
python3 tests/mkemmc.py <folder with the firmware images> wt.img
```

### The app

On Windows the phone is a program with a window of its own, shaped like the phone. Two programs belong to it:

- **Redmi 2 Setup.exe** installs it: `python gui\build_setup.py` makes this one file with the C# compiler that is part of Windows. It copies the app to `%LOCALAPPDATA%\Programs\Redmi2` and puts "Xiaomi Redmi 2" on the desktop and in the Start menu. Run a newer one to update. Windows' Settings > Apps removes the app, but not the phone's storage in WSL.
- **Redmi 2.exe**, behind these icons, starts it. It asks whether to continue from the savepoint or to boot cold; without a savepoint the cold boot is preselected. Recovery and Fastboot can be chosen too. Everything except continuing deletes the savepoint. A second click brings the open window forward.

They need Python from python.org (Setup adds Pillow if it is missing), the emulator built as above, and the phone's storage. If one of them is missing, they say which. The programs are not signed, so Windows may warn about them on another computer. Without installing:

```
pythonw gui\phone_app.pyw [--distro Ubuntu] [<disk.qcow2>]
```

`<disk.qcow2>` is a path in WSL that must exist, `~/msm8916-qemu/work/phone.qcow2` unless given. Click to touch, drag the frame to move the window; the three keys and the side buttons work. Android switches its display off after a while and then ignores touches, like the real phone; the window says so, and the power button wakes it. The "…" button or a right click has everything else: restarting, ADB and Fastboot, backups, screenshots and window sizes.

Closing the window makes a savepoint of the running phone in its disk image, which takes about 10 seconds and 1 GB. Continuing from it takes 8 seconds until the home screen reacts, instead of 2 to 4 minutes for a cold boot. After that:

- The phone's clock is behind by the time it was closed: Android only reads the clock chip when it starts. Set it in Android's settings or restart the phone.
- A state saved by a different build of the emulator may not load. The app then says so and keeps it; the power button tries once more and otherwise starts normally, as after a power cut.

**Several phones.** The button with the phone's name in the launcher lists all phones and has:

- "New phone…": as it left the factory. Its first start takes 10 to 15 minutes.
- "Copy this phone…": with everything on it, also its savepoint. The copy has the same serial number.
- "Rename…", "Reinstall…" (back to the state from the factory) and "Delete…", which cannot be undone. Reinstalling keeps the old storage as `<disk>-before-reinstall.qcow2` until the next time; "Restore a backup…" accepts it.

"Open another phone" in the "…" menu starts one more beside the open one. Each has a window, a storage and addresses of its own (phone 2: ADB at 8927, Fastboot at 8928, and so on) and needs 2 GB of memory; with less, a second one refuses to start. Phones after the first are in the folder `phones` beside `phone.qcow2`. New ones are layers on the factory image: `factory.img` in the folder of the first phone, or else the image that the phones are layers on already. That image must not be changed or moved.

**Restarting.** "Restart into Android / Recovery / Fastboot" asks Android or Fastboot first. Where that is impossible (no authorised ADB; Fastboot has no command for the recovery; Xiaomi's Android answers "reboot bootloader is disabled") the phone is reset with the keys held that lead there. With ADB, `sync` comes before that; without it, the app warns that unwritten data is lost.

**ADB and Fastboot.** The emulated USB cable leads to this computer. `gui/usb_link.py` is the USB host and serves both on this computer only, without a driver, on Windows and Linux:

```
adb connect 127.0.0.1:8917                 # the app does this by itself
fastboot -s tcp:127.0.0.1:8918 getvar product
```

"Connection to this computer…" shows what the phone offers, opens a command window where `adb` and `fastboot` already mean this phone, and can lead the cable to a wall charger instead. Android offers ADB only after USB debugging was switched on in its settings, and asks on its screen whether this computer may; the screen has to be on and unlocked to see that. `fastboot devices` does not list phones on the network. Google's platform tools must be installed (`winget install Google.PlatformTools`; the Linux setup installs them). Files travel at about 1 MB/s. Only ADB and Fastboot are passed on, not file transfer (MTP).

**Backups.** "Back up the storage…" writes the whole eMMC with all partitions to one file: compressed (`.qcow2`, 1.6 GB in 13 to 19 s here) or raw (`.img`, 8.6 GB). A running phone is saved, copied and continued, which interrupts it for that time. "Restore a backup…" checks the file, replaces the phone's storage and starts it cold. The storage of before stays as `<disk>-before-restore.qcow2` until the next restore; restoring that file undoes it. An interrupted copy leaves the phone as it was.

The button with the sliders opens "Battery and sensors". What you set there is what the emulated chips measure, so Android's own drivers find it: battery level, voltage and temperature, the USB cable, the temperatures of the processor and the power chip, the position of the phone (screen rotation and compass follow), turning and shaking, light, and proximity. It also shows the colour of the notification light. The phone reacts like a real one:

- At 0 % without a cable, and with a battery hotter than 68 °C, Android shuts down. It does not change its mind when the value is normal again. Its display goes dark and it ignores every touch while it looks for the missing modem, for more than 6 minutes in one case. The window says so; "Cut the power…" is quicker. The sliders stop before such values unless "Allow values that switch the phone off" is ticked.
- When the processor gets hot it is slowed down. At 94 °C three of its four cores stop until it has cooled down, and from 97 °C the phone switches off.
- The settings survive restarts and "Save and close". A phone that was switched off starts with the normal values.

Scripts can do the same through QMP, with `qom-set` on `/machine`: `battery-percent`, `battery-microvolts`, `battery-temperature`, `usb-cable`, `cpu-temperature`, `pmic-temperature`, `acceleration-x` (`y`, `z`; thousandths of g), `rotation-x` (degrees per second), `magnetic-x` (nanotesla), `light` (lux), `proximity` (0 to 2047); `led-color` can only be read.

### The app on Linux

```
python3 gui/build_setup_linux.py      # makes redmi2-setup.run, one file
bash redmi2-setup.run                 # on the computer that gets the phone
```

`redmi2-setup.run` does everything there, as a normal user:

1. It lists the distribution's packages it needs and installs them after asking (`sudo`, `doas` or `su`). It knows pacman (EndeavourOS, Arch, Manjaro), emerge (Gentoo), dnf (Fedora), zypper (openSUSE) and apt (Debian, Ubuntu, Mint, Pop!_OS); elsewhere it says what is missing. On Gentoo it also writes `/etc/portage/package.use/redmi2`, which switches Tk on for Python and Pillow. No Arm compiler is needed: the boot ROM substitute is inside.
2. Its window builds the emulator for this processor and makes the phone's storage from a firmware package that the user already has: a `.tgz` or `.tar` with the phone's images, `rawprogram0.xml` and `patch0.xml` in a folder `images`. Only one version was tested. The very first start of that phone takes 10 to 15 minutes.
3. It adds "Xiaomi Redmi 2" to the menu, with the same launcher and window as on Windows. "Remove this program" in the icon's menu, or `redmi2 --uninstall`, removes it and keeps the phone unless told otherwise.

Everything is in `~/.local/share/redmi2` (the phone is `phone.qcow2`, on top of `factory.img`), `~/.cache/redmi2` (the emulator's source), `~/.local/bin/redmi2` and the menu entry. A newer `redmi2-setup.run` updates it.

The window needs X11 or XWayland. Tried from start to end on Arch Linux only, in a container with Openbox; the package names of the other distributions were looked up in their package lists, but setup has not run there.

### Fairphone 4

The Fairphone 4 (`-M fairphone4`) runs its own unmodified firmware (XBL, AOP, TrustZone, hypervisor, UEFI, ABL), Fastboot, Recovery and Android 15 with its own Adreno 619 graphics driver, camera pipeline, NFC controller, virtual LTE modem (3GPP test PLMN `001-01` and official test IMEI `004999010640000`) and single-AP shared Wi-Fi (`"Fairphone Wi-Fi"` via QEMU `libslirp` user-mode NAT); see [fairphone4-plan.md](../fairphone4-plan.md) for hardware details and limits.

**One-command setup (macOS, Linux and, for Windows, WSL).** You need the Fairphone 4's factory firmware images (`rawprogram*.xml`, `super.img`, `userdata.img`, `frp_for_factory.img`, etc. — not included in this repository) as a folder or `.zip`/`.tar.*` archive:

```
# macOS (uses Apple Silicon HVF acceleration automatically on M3 or later)
bash gui/setup_fp4_mac.sh /path/to/fairphone4-firmware

# Linux, or WSL on Windows
bash gui/setup_fp4_linux.sh /path/to/fairphone4-firmware
```

Each script checks and offers to install missing build and runtime dependencies (Homebrew on macOS; `pacman`, `dnf`, `zypper` or `apt-get` on Linux), builds QEMU via `build.sh`, prepares `~/msm8916-qemu/work-fp4` (first run takes about 15 minutes and ~10 GB), and installs the desktop app (`~/Applications/Fairphone 4.app` on macOS, or `~/.local/bin/fairphone4` and an application-menu launcher on Linux). Run the script again without a firmware path to rebuild QEMU and update the app without recreating storage; on Linux, `--uninstall` removes the launcher while keeping phone storage.

**On Windows** the emulator and the phone's storage are in WSL, and the window is a Windows program:

1. In WSL (tried with Ubuntu 24.04), run `setup_fp4_linux.sh` as above.
2. In Windows, `python gui\build_setup.py --fairphone` makes **Fairphone 4 Setup.exe**. It copies the app to `%LOCALAPPDATA%\Programs\Fairphone4` and puts "Fairphone 4" on the desktop and in the Start menu. It needs Python from python.org. Windows' Settings > Apps removes the app, but not the phone's storage in WSL.

Without installing: `pythonw gui\fp4_app.pyw [--distro Ubuntu] [<folder in WSL>]`, `~/msm8916-qemu/work-fp4` unless given. The mouse and keyboard mode needs `adb` in WSL (`sudo apt install adb`).

Without the installer scripts, build QEMU with `bash build.sh`, prepare storage with `python3 tests/fp4_android.py <firmware folder> ~/msm8916-qemu/work-fp4`, and launch:

```
python3 gui/fp4_app.pyw [~/msm8916-qemu/work-fp4]
```

**Using the Fairphone 4 app:**

- **Real frame and side keys.** The window uses a Fairphone 4 front frame with right-side Volume Up, Volume Down and Power buttons. Drag the frame to move the window; closing the window asks Android to shut down cleanly.
- **ADB and Fastboot.** Click the **`>_`** button on the floating toolbar (or **ADB & Fastboot connection…** in the `⋯` menu) to see USB status, switch the USB cable between computer and wall charger, copy ready-to-use `adb` (`127.0.0.1:8937`) and `fastboot` (`tcp:127.0.0.1:8938`) commands, or open a terminal preconfigured with `ANDROID_SERIAL` and `fastboot`. On first ADB connection from your computer, accept the "Allow USB debugging?" prompt on the phone's screen.
- **Fastboot and Recovery.** Use **Boot / Restart into** in the **`>_`** window (or **Restart into Android / Fastboot / Recovery** in the `⋯` menu) to boot or restart directly into Fastboot or Recovery. In Recovery, press Power + Volume Up to open the menu and Volume keys to navigate.
- **Touchscreen or Android mouse & keyboard.** By default clicks simulate a finger on the touchscreen. Choose **Input → Mouse & keyboard (Android pointer)** in the `⋯` menu (once Android is running and ADB is authorized) to attach a virtual USB HID mouse and keyboard over `/dev/uhid` (`gui/fp4_hid.c`): the pointer is captured inside the phone frame so it never escapes while steering the real Android cursor (left-click/drag, right-click = Back, middle-click = Home, scroll wheel) and full keyboard input. Press **Control+Option** (macOS) or **Ctrl+Alt** (Linux and Windows) — or switch windows — to release the pointer, click the screen to capture it again, or switch back to **Touchscreen (simulated finger)** at any time.
- **Shared Wi-Fi and virtual LTE modem.** Unmodified Android 15 sees a virtual LTE cell tower (3GPP test PLMN `001-01`, 4 bars) with the official 3GPP/GSMA test IMEI (`004999010640000`, never a real device identity) so telephony-dependent apps such as My Fairphone work without crashing. Turning Wi-Fi on in Android Settings discovers a single open network, **`Fairphone Wi-Fi`**, bridged directly to your computer's internet connection via QEMU user-mode NAT (`libslirp`, enabled automatically by `Fairphone 4.app` and `tests/fp4_android.py`).
- **Speed mode & Metal GPU acceleration (macOS).** On Apple M3 or later Macs, 64-bit Android code runs natively through Hypervisor.framework (`FP4_M4=1`, bringing cold boot from ~7 minutes down to ~1.5–2 minutes). Use **Speed** in the `⋯` menu (or `FP4_M4=0`) to switch to software-only TCG emulation. On macOS, the emulated Adreno 619 GPU also automatically accelerates fragment shading, blending, GMEM tile resolves, and blits on the Mac's GPU via Apple Metal (`msm_a6xx_metal.m`), reducing Android UI median frame times from ~4,650 ms (software) to ~150 ms on an Apple M4. Set `FP4_METAL=0` to force software GPU rendering (or `FP4_METAL_LOG=1` for Metal diagnostics).
- **OpenGL GPU acceleration (Windows and Linux).** `msm_a6xx_gl.c` does the same with OpenGL 4.5: the phone's shaders are translated to GLSL and run on the computer's graphics card. In WSL that is the card of the Windows PC, through Mesa's Direct3D 12 driver (`GALLIUM_DRIVER=d3d12`, which the emulator chooses by itself there). Without a graphics card the software renderer draws; the emulator says at its start which of them it uses. `FP4_GL=0` forces software, `FP4_GL=force` accepts OpenGL in software too, `FP4_GL_LOG=1` prints numbers every 10 s. The processor remains software-only there: a PC is not an Arm computer. On a Ryzen 9 5950X with a GeForce RTX 5070 Ti, a picture takes 130 ms (median while scrolling in Settings), or 200 ms in the first minutes, when Android is still busy, where the software renderer took 1,150 to 1,450 ms. The start of Android, about 7 minutes, is work for the processor and no faster with it.
- **Translations of several processes (patch 0035).** Each CPU keeps the address translations of its last eight processes, as real cores do, instead of looking everything up again at every change. In a 64-bit Linux on eight CPUs, changes of the process and starting one got about 60% faster, mapping memory 40%. On the Fairphone 4 the first start of Android went from 761 to 575 s and a frame of scrolling in Settings from 77 to 65 ms; later starts (about 330 s) and opening an app take as long as before.
- **Faster later starts (patch 0036, `gui/fp4_gui.py`).** When one page is invalidated, which Android does tens of thousands of times a second while it starts, the CPUs forget little more than that page, and the table of recently used code is four times as large. With 14 GiB of memory or more, 2 GiB of translated code are kept instead of 1 GiB, which one start nearly fills. And on a PC with 24 threads or more the phone's clock only runs at half speed once Android's own programs run, not before. On a Ryzen 9 5950X, later starts went from 277-297 s to 215-225 s (two to three starts each).

### In a web browser

```
python3 gui/phone_gui.py --base <image.qcow2> <disk.qcow2>
```

It prints the address to open. `<disk.qcow2>` keeps the phone's state; the first time it is created as a layer on `<image.qcow2>`, such as the result of `tests/android.py --full`. Ctrl+C switches the phone off like removing its battery; the phone's own power menu is gentler, but Android then waits for the missing modem for ever: switch off half a minute after the display has gone dark. Android takes 2 to 4 minutes to start, and longer until it reacts within seconds; meanwhile it may say that something "isn't responding" (choose "Wait").

| Test | What it proves |
|---|---|
| `tests/run.py` (no firmware needed) | Bare-metal checks of single devices, among them drawing with the GPU and TLB flushes between cores |
| `tests/uboot.py <u-boot-dtb.bin>` (no firmware needed) | Upstream U-Boot starts |
| `tests/lk.py <lk.bin>` (no firmware needed) | Little Kernel built from source reaches Fastboot |
| `tests/fastboot.py <lk.bin> [--kernel]` (no firmware needed) | Fastboot commands and flashing; `--kernel` uses the real `fastboot` program (needs passwordless sudo and `vhci-hcd`) |
| `tests/aboot.py [--chain] <wt.img>` | Xiaomi's `aboot`; with `--chain` the whole original boot chain |
| `tests/fairphone4.py` (no firmware needed) | The start of a second phone, see [its plan](../fairphone4-plan.md): processors, interrupts, timers, UART, UFS and the crypto engine |
| `tests/fp4_linux.py <linux folder>` (no firmware needed) | Mainline Linux starts on the second phone and uses its storage; `tests/fp4_linux.config` says how to build the kernel |
| `tests/contexts.py <arm64 kernel>` (no firmware needed) | No CPU uses translations of another process, or from before a change, while many processes map, copy and run pages and change CPUs, also in pages of 2 MiB |
| `tests/fp4_xbl.py <firmware folder>` | The second phone's own firmware runs: XBL, the power processor's program, TrustZone, the hypervisor and UEFI, up to the first line of ABL |
| `tests/fp4_fastboot.py <firmware folder>` | The second phone's own Fastboot answers on USB, says that it is locked, refuses to erase, write and unlock, and is still locked at the next start |
| `tests/fp4_recovery.py <firmware folder>` | The second phone's own Recovery starts, shows its screen and obeys the keys; the kernel sees a finger |
| `tests/fp4_android.py <firmware folder> <prepared folder>` | The second phone's own Android starts from unchanged partitions, on encrypted storage, and `adb shell` works on it. The first run prepares the phone, which takes 15 minutes and 10 GB |
| `tests/a6xx.py <qemu build folder>` (no firmware needed) | The second phone's GPU model: number formats, shader instructions, textures, the internal memory and drawing. With a graphics card, drawing is repeated on it and compared |
| `tests/m4test.py` (no firmware needed, Apple M3+) | 64-bit EL1/EL0 Hypervisor.framework execution alongside TCG on 8 cores |
| `tests/twrp.py <wt.img> <twrp.img>` | Flash TWRP, then screen, touch, ADB, clock, battery, temperatures, every sensor, notification light, saving and resuming, restarts (2 to 4 minutes) |
| `tests/android.py [--full] <wt.img> <twrp.img> [result.qcow2]` | `adb shell` on Xiaomi's original Android, its services and sensors, unplugging the cable (1 to 3 minutes); `--full` waits until Android has started completely, looks for the setup assistant on the screen and asks the graphics driver for failures (about 15 minutes) |
| `tests/alarm.c` | Real-time clock alarm; build it static for Arm and run it in TWRP |
| `tests/install.py <wt.img> <twrp.img> <rom.zip> <result.qcow2>` | Install a ROM ZIP and compare the partitions with it (10 to 40 minutes) |
| `tests/rom.py <rom.zip> <wt.img> <disk>` | Only the comparison |

`tests/phone.py` drives the phone (buttons, finger, screen, console) and `tests/usbip.py` is a USB host with Fastboot and ADB, so neither needs a kernel driver.

`wt.img` is the storage made by `tests/mkemmc.py`, `twrp.img` a recovery image and `rom.zip` a system package for this phone. None of them is part of this repository.

## Run the phone by hand

```
bash firmware/pbl/build.sh /tmp/pbl.elf
~/msm8916-qemu/qemu/build/qemu-system-aarch64 -M wt88047 \
    -cpu cortex-a53,aarch64=off -device loader,file=/tmp/pbl.elf,cpu-num=0 \
    -drive if=sd,format=raw,file=wt.img -serial stdio \
    -chardev socket,id=usb,host=127.0.0.1,port=3240,server=on,wait=off \
    -global msm-ci-udc.chardev=usb
sudo python3 tests/usbip.py attach 3240      # then use fastboot and adb
```

- Buttons are the keys `power`, `volumeup` and `volumedown`. Volume down at reset gives Fastboot, all three together the recovery.
- The mouse is the finger.
- The original firmware is 32-bit throughout, hence `aarch64=off`.
- The first `if=sd` drive is the eMMC, the second the SD card slot.
- `mkemmc.py` puts the eMMC's two boot partitions and its RPMB (4 MiB each) in front of the user area. The machine looks where the partition table is, so older images without them still work.

### USB debugging

A factory system does not offer ADB: its owner has to switch on "USB debugging" and accept the computer's key on the screen. Android's screen is not drawn yet, so `usbip.ENABLE_ADB` makes the same two settings from TWRP, in the data partition (`persist.sys.usb.config` and `adb_keys`). The boot and system partitions are not touched. ADB still refuses computers whose key is not there.

## What is modelled

| Block | State |
|---|---|
| 4x Cortex-A53, GICv2, QTimer | QEMU's models; the GIC is patched to wake sleeping cores |
| Core power-down and voltage (SAW2) | `msm8916_regs.c`; a core that sleeps is reset and restarts in TrustZone; a new voltage is accepted and has no effect |
| RPM (Cortex-M3) | `msm8916_rpm.c`; runs the original firmware |
| UART1, UART2 | `msm_uartdm.c` |
| Clocks (GCC) | `msm8916_gcc.c`; handshakes only, no rates; GPU power switch |
| GPIO and pins (TLMM) | `msm8916_tlmm.c`; input, output, pulls, interrupts |
| SPMI arbiter and PM8916 | `msm_spmi_arb.c`, `pm8916.c`; keys, resets, ADC, temperature, real-time clock, alarm, cable, interrupts |
| SMB1360 charger, fuel gauge | `smb1360.c`; level, voltage, temperature and cable can be changed at any time |
| SD/eMMC controllers | `msm_sdhci.c` around QEMU's SDHCI; QEMU's eMMC card, patched |
| USB device controller | `msm_ci_udc.c`; exported with USB/IP; `gui/usb_link.py` turns that into ADB and Fastboot over TCP |
| Display (MDP5, DSI, panel) | `msm_mdss.c`, `msm_dsi_panel.c`; RGB layers and blending, no YUV |
| SMMU | `msm_smmu.c`; translates for the display and the GPU |
| Idle time | `idle_skipper.c`; not hardware. While Android starts, its sound driver waits 160 s for a sound card that would need the missing modem. The app and the browser interface let the emulator put the clock forward whenever all cores and the GPU sleep, during the first 200 s or until the first touch or key. Every timer still fires in order |
| Adreno 306 GPU | `msm_a3xx.c`: command processor, in a thread of its own; `msm_a3xx_draw.c`: vertices, triangles, depth, blending, tile memory; `msm_a3xx_shader.c`: runs the driver's compiled shaders; `msm_a3xx_texture.c`: textures. All in software, on one core. The PC's graphics card is not used: while the home screen and the settings are in use, this thread works about 5% of the time (25% at most), so a faster GPU would hardly be noticed |
| Crypto engine | `msm_ce.c` |
| BAM DMA | `qcom_bam.c` |
| I2C controllers | `msm_qup_i2c.c` |
| FT6436 touch | `ft6436.c`; one finger, also on the menu, home and back keys below the display |
| Motion, compass, light and proximity sensors, notification light | `wt88047_sensors.c`; measurements can be changed at any time |
| Temperature sensors of the SoC (TSENS) | `msm8916_regs.c`; one temperature for all of them, limits and their interrupt |
| Fuses, DDR controller, random numbers, watchdog | `msm8916_regs.c`; as far as the firmware needs |
| Video codec, modem, Wi-Fi, Bluetooth, GPS, audio, cameras | Not modelled; see below how Android copes |

`patches/` changes QEMU itself: block transfers of the SD bus in batches (speed), one eMMC sleep state that made QEMU abort, the GIC's wake outputs, SEV instructions that woke every CPU (speed; Android's services failed to start in time without it), TLB flushes that woke idle CPUs (speed), TLB flushes of a page that stopped every CPU although no other one had used it (speed), the lock that all cores and devices share, which system calls, page faults and clock reads no longer take (speed), and interrupt masking and jumps between translated blocks, which did more work than needed (speed), multi-block transfers, which moved one byte at a time and asked for each whether the eMMC was still there (speed), TLB flushes for all cores, which stopped everybody instead of waiting only for the cores concerned (speed), the extended power states of PSCI (Fairphone 4), the UFS boot units, serial number and replay-protected memory (Fairphone 4), a way for a controller to encrypt what the UFS storage reads and writes (Fairphone 4), a bit that says how cores are numbered (Fairphone 4), address translations that programs use for a moment after they took them out of the table (Fairphone 4), a clock that can run slower than the real one (Fairphone 4), the GICv3's request to wake cores that are marked as asleep (Fairphone 4), large pages and TLB flushes for other cores, which cost more than the work itself (speed), a clock that stands still while a Mac sleeps, the virtual half of the memory-mapped timer (Fairphone 4), a protection of translated code on Macs that was switched although it was right already (speed), a clock that a device can put forward and that then loses its lead, and the eMMC's reliable writes, which were limited to one sector: Linux then completed a page in parts, and ext4 of this kernel waits forever for such a page.

`firmware/stub.c` is a small guest program that stands in for SBL1 and TrustZone when `aboot` or Little Kernel is started alone. `firmware/pbl` stands in for the boot ROM, which cannot be obtained: it reads SBL1 from the eMMC and passes on the data SBL1 expects.

## Deviations from real hardware

Keep this list complete. Each entry is a place where passing tests does not mean the hardware is right. "Inferred" means: worked out from what guest software does, not from documentation or a real phone.

| # | Deviation | Consequence |
|---|---|---|
| 1 | The boot ROM is a substitute; what it hands to SBL1 is inferred | The first stage of the real power-on path is untested, and so is Qualcomm's emergency download mode |
| 2 | The boot ROM substitute checks no signature | Secure boot is not enforced |
| 3 | `RMR` warm reset is ignored | Not needed: this phone's firmware is 32-bit throughout. A 64-bit TrustZone could not start |
| 4 | Clocks have no rates, and devices run with their clock off | Missing clock setup goes unnoticed |
| 5 | DDR needs no training; its controller and PHY only answer what SBL1 polls (inferred) | DDR setup bugs are invisible |
| 6 | Fuse and chip version values are partly guesses | Firmware could take other paths on a real phone |
| 7 | Memory protection units store their settings but protect nothing | TrustZone's isolation is not enforced |
| 8 | L2, core power, core voltage and idle handshakes answer at once, with fixed values inferred from TrustZone | Power bugs are invisible; no power is modelled |
| 9 | RPM registers are inferred from its firmware | |
| 10 | UART sends instantly; no DMA, breaks or errors | Drivers using BAM on the UART will not work |
| 11 | QTimer frame 0 has no second (EL0) view | Accesses to 0x0b022000 hit a placeholder |
| 12 | 256 shared interrupts; GIC has QEMU's ID registers | The real values are unknown or differ |
| 13 | Reset values are mostly zero | Not checked against the reference manual |
| 14 | Pin functions do not route signals | A wrong pin setup goes unnoticed |
| 15 | PMIC regulators and pins have no effect; subtypes are plausible values | Power sequencing is untested |
| 16 | The real-time clock starts at the host's time | A real one counts from an arbitrary start |
| 17 | Battery level, voltage, temperatures and sensors only change when somebody sets them: using or charging the phone does not. No current is reported, and all sensors of the SoC show one temperature. The scale of the SoC's sensors is what Linux assumes without calibration fuses | Discharge curves, charging current and heat are not simulated |
| 18 | SMB1360 registers are inferred from a driver; its revision is a guess | |
| 19 | SD capabilities, controller version and the behaviour of the power interrupt are inferred | Drivers may choose different modes |
| 20 | eMMC is QEMU's: no HS200 and no manufacturer data of the real part. That reliable writes may have any length is assumed, not read from a real one. The sizes of the boot partitions and the RPMB are guesses, and the RPMB's key and write counter are lost when QEMU ends | Tuning code is untested; secure storage does not survive |
| 21 | USB reaches the host over USB/IP, without electrical signalling; at the other end is a computer or a wall charger (`wall-charger` on `/machine`, noticed when the cable is plugged in) | Other chargers and cable errors are untested |
| 22 | The SMMU does not check permissions, has no stage 2 and only covers the display and the GPU; streams without a mapping pass | |
| 23 | The display reads a whole frame at once, has no YUV layers, and brightness has no visible effect | Tearing and dimming are invisible |
| 24 | The panel's timing and most of its commands are ignored | |
| 25 | One finger, no pressure, a fixed 100 reports a second | Multi-touch is untested |
| 26 | The crypto engine's AES path was never exercised by a test | |
| 27 | Random numbers of the stub (not of the original chain) are predictable | Do not rely on them |
| 28 | Timing is that of the host | TWRP takes about half a minute to start, a few seconds on a phone; Android's first start takes far longer than on a phone |
| 29 | The GPU's microcode is loaded but not run: its commands are modelled from Mesa's descriptions. Everything before a command has finished when the next one starts, and performance counters stay at zero | Synchronization bugs go unnoticed; a single draw that takes too long could look like a hang to the driver |
| 30 | The Wi-Fi processor does not exist. TrustZone's steps to start it are answered (inferred), then it stays silent | Linux gives up after three tries of 10 s. Meanwhile other programs wait |
| 31 | The modem processor does not exist and never answers | Its driver and Android's radio services retry forever; no telephony, and no sound either, since audio runs on that processor |
| 32 | Sensors measure what somebody sets (at first: phone flat and still, lit room, nothing near), with a little artificial noise. The axes were compared with what Android shows; the strength of the magnetic field is invented, and the gyroscope does not follow when the position is changed | Sensor fusion that needs all of them to agree sees contradictions while the phone is being turned |
| 33 | The clock controller's frequency counter always reads zero | Correct only for clocks that do not run, such as Wi-Fi's |
| 34 | GPU features that are missing: compressed and YUV textures, border colours, anisotropic filtering, shadow comparison, several samples for each pixel, raster operations other than copy, compute shaders. Some are reported with `-d unimp` | Applications that use them are drawn wrong |
| 35 | GPU details that are inferred: the order of pixels in tiled textures and in tile memory, the missing components of one- and two-byte textures, how rectangles get their coordinates, the precision of half floats, `CP_WFI_PEND_CTR`, the window at 0x2800 to the SMMU, that the window offset only counts with `ENABLE_GMEM`, that the pitch of a render target has no effect in tile memory, some rarely used shader instructions | Small differences in pixels from a real phone; not compared with one |
| 36 | While the app starts the phone, time in which everything sleeps is skipped (`skip-idle-seconds`; off by default, so in the tests too). Then the clock runs 1/16 slower until the lead is gone | The phone's time of day is up to 2 minutes ahead after a start and right again after about half an hour, unless it is saved before |

Registers were taken from the Little Kernel, U-Boot and Linux drivers, from Arm's public specifications, and from disassembling the phone's firmware and kernels. The Qualcomm reference manual and real hardware have not been consulted.

## License

GPL-2.0-or-later for the code files of this repository, see [LICENSE](../LICENSE). `patches/` changes files of QEMU, which keep the license they have there; QEMU as a whole is under GPL version 2.

`gui/fp4_frame.png` is adapted from *Flat UI Grey (51536052830).png* by Fairphone on Wikimedia Commons (`https://commons.wikimedia.org/wiki/File:Flat_UI_Grey_(51536052830).png`), cropped to the front view with a transparent display cutout, and is licensed under [Creative Commons Attribution-ShareAlike 2.0 Generic (CC BY-SA 2.0)](https://creativecommons.org/licenses/by-sa/2.0/); see [gui/fp4_frame.png.license](gui/fp4_frame.png.license).
