<div align="center">

[中文](README.md) | English

## OpenTune – AI Pitch Correction Software
<img width="1672" height="941" alt="OpenTune main image" src="https://github.com/user-attachments/assets/822c7d23-9e12-4f26-afd7-5ae1587d46c7" />

Preserving formants, pitch shifting without distortion

OpenTune is an open-source pitch correction tool based on neural vocoders. Unlike traditional DSP algorithms that directly shift pitch, it uses the NSF-HiFiGAN vocoder to regenerate vocals while preserving the original formants, maintaining natural, solid sound quality even with extreme pitch adjustments.

</div>

<div align="center">

## ✨ Key Features

<img width="1672" height="941" alt="OpenTune features" src="https://github.com/user-attachments/assets/37c38b4a-040e-4ce2-96fc-053e46c35d05" />

**Per-note EQ processing: convenient, fine-grained editing that other DAW plugins can't deliver**

**Light pitch mode: By combining with DSP algorithms, it achieves more natural transposition within one octave — first-tier sound quality for small corrections, and industry-leading natural results for large shifts.**

Formants preserved: Changing pitch barely affects the timbre — a difference you can hear instantly

AI resynthesis: Deep learning-based vocoder, not traditional pitch shifting

Auto-Tune/Melodyne-like workflow: Hand-drawing, note, and anchor tools — everything you need to get into the flow fast

Built-in automatic key detection: Start correcting right away — accurate even without correction, and even more accurate after

Multi-scale correction: Chromatic, Major, Minor, Pentatonic, Dorian, Mixolydian, Harmonic Minor

Audio formats: WAV, FLAC, OGG, MP3 import

AI engine: FCPE pitch extraction + PC-NSF HifiGAN vocoder (ONNX Runtime inference)

Dual-format output: Standalone executable + VST3 plugin (with ARA2 extension support)

GPU-accelerated inference: Windows DirectML / macOS CoreML

Multi-language interface: Chinese / English / Japanese / Russian / Spanish

Open source and free: Permanently free, community-driven, continuously iterating

</div>

## 🧠 Project Philosophy
AI exists to help people, with a human-centered approach to provide a better creative experience.

In today's music production where AI is deeply involved, mixing and audio editing are still often limited by recording quality, consuming significant time. OpenTune aims to use open technology to enable every creator to process vocals more freely, focusing energy back on the music itself.


## 📥 Download and Usage
Please visit the [Releases](https://github.com/YuFeng926/OpenTune/releases) page to download the latest installation package.

For detailed per-platform installation steps (Windows ZIP, macOS DMG install script and Gatekeeper handling, VST3 install location) and the runtime file structure, see [INSTALL.en.md](INSTALL.en.md).

To control local OpenTune from OpenCode, Claude Code, or Codex CLI, see the [MCP setup guide (Chinese)](Integrations/opentune-mcp/README.md).


## 💻 Supported CPUs and GPUs

**Baseline**: 64-bit Windows 10 1903 or later, or macOS 12.0 or later. Both the application and the inference runtime are built against the baseline instruction set; AVX2 is not required.

| Tier | Intel | AMD | Memory |
|---|---|---|---|
| Minimum | Core i5-2400 | FX-6300 | 8 GB |
| Recommended | Core i5-6400 | Ryzen 5 1600 | 16 GB |
| Comfortable | Core i7-8700 and above | Ryzen 5 3600 and above | 16 GB or more |

**GPU (Windows / DirectML)**

| Tier | NVIDIA | AMD | Intel | VRAM |
|---|---|---|---|---|
| Minimum | GeForce GTX 650 | Radeon HD 7750 | HD 4400 | 1 GB |
| Recommended | GeForce GTX 1060 | Radeon RX 580 | Iris Xe | 4 GB |
| Comfortable | GeForce RTX 3060 and above | Radeon RX 6600 and above | Arc A750 and above | 6 GB or more |

- The GPU needs DirectX 12 support with a driver that provides Shader Model 6.0: NVIDIA 387.92 or later, a 2018 or later AMD Adrenalin driver, a 2018 or later Intel driver. GPUs older than Kepler (GTX 500 and earlier) and out-of-date drivers run inference on the CPU.
- DirectML 1.15.4 and DirectX 12 Agility SDK 1.619.5 (`DirectML.dll`, `D3D12\D3D12Core.dll`) ship with the app and do not rely on the system copies, so the only system component needed is the graphics driver.
- Machines with several GPUs are served by "discrete first, then largest VRAM"; software renderers and Microsoft Basic Render Driver are skipped; "CPU priority" can be selected manually in Preferences → Audio.
- The models total about 100 MB, and VRAM usage does not grow with song length.

**macOS (CoreML)**: Intel Macs supported by macOS 12 (2015 and later models) and every Apple chip run natively from one Universal2 package, and Intel hosts on Apple Silicon can load the plugin through Rosetta. On Apple Silicon CoreML schedules the GPU and the Neural Engine; on Intel Macs it schedules the CPU and the GPU.


## 🔨 Build Instructions
For system requirements, third-party dependency preparation, build commands, build artifacts, and troubleshooting, see [BUILDING.en.md](BUILDING.en.md).


## 🙏 Acknowledgments

- **[OpenVPI Team / Diffsinger Community Vocoder](https://github.com/openvpi/vocoders)** — High-quality vocoder implementation, a core component of this project.
- **[yxlllc / RMVPE](https://github.com/yxlllc/RMVPE)** — RMVPE weights, significantly improving pitch extraction accuracy and robustness.
- **[吃土大佬 (CNChTu) / FCPE](https://github.com/CNChTu/FCPE)** — FCPE pitch model, the F0 extraction engine in the current version.
- **[JUCE Framework](https://github.com/juce-framework/JUCE)** — Cross-platform audio framework.
- **[avaneev / r8brain-free-src](https://github.com/avaneev/r8brain-free-src)** — Efficient resampling algorithm.
- **[Celemony / ARA SDK](https://github.com/Celemony/ARA_SDK)** — ARA2 extension support.

All projects follow their own open-source license agreements. Thanks to the open and sharing spirit of these project authors and teams.


## ☕ Support This Project

This project is primarily developed by 风语 @ DAYA STUDIO. We are currently dedicated to exploring the limits of acoustic synthesis models and building cutting-edge audio editing tools.
If OpenTune has helped your work, feel free to buy us a coffee!

<p align="center">
  <img src="assets/wechat-pay.png" alt="WeChat Pay" width="200" />
  <img src="assets/alipay.png" alt="Alipay" width="200" />
</p>

> Donations are voluntary support. They do not purchase feature priority and do not affect the handling order of issues.


## License
AGPL V3.0
