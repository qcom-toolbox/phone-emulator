# Emulated Xiaomi Redmi 2

A model of the hardware of a real phone from 2015 (Snapdragon 410, MSM8916) for QEMU, with an app for Windows and Linux. The phone's own bootloader, recovery and Android run on it unmodified, but **none of them is included, and this repository does not say where to get them**.

- [What it is, how to build and use it, and what it cannot do](msm8916-qemu/README.md)
- [Fairphone 4](fairphone4-plan.md): a second phone in progress; its own firmware runs up to its bootloader, whose Fastboot answers and says that it is locked, and its Recovery, which shows its screen; its own Android starts without a screen and offers ADB
- [The research at the start of the project](phone-emulator-report.md)

Independent project, not connected with Xiaomi, Qualcomm or Google. License: [GPL-2.0-or-later](LICENSE).
