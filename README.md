# Emulated Xiaomi Redmi 2 & Fairphone 4

Models of the hardware of two real phones for QEMU — a Xiaomi Redmi 2 (Snapdragon 410, MSM8916) and a Fairphone 4 (Snapdragon 750G, SM7225) — with desktop apps for macOS, Linux and Windows. Each phone's own bootloader, recovery and Android run on it unmodified, but **none of them is included, and this repository does not say where to get them**.

- [What it is, how to build and use both phones, and what they cannot do](msm8916-qemu/README.md)
- [Fairphone 4](fairphone4-plan.md): detailed hardware status, limits, camera/NFC/GPU models, and Apple Silicon HVF acceleration
- [The research at the start of the project](phone-emulator-report.md)

Independent project, not connected with or endorsed by Xiaomi, Fairphone, Qualcomm or Google. Product names only say what is emulated.

License: [GPL-2.0-or-later](LICENSE) for the code of this repository. The Fairphone 4 front frame image (`msm8916-qemu/gui/fp4_frame.png`) is adapted from Fairphone's *Flat UI Grey* render on Wikimedia Commons under [CC BY-SA 2.0](msm8916-qemu/gui/fp4_frame.png.license).
