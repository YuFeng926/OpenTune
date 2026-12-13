# Download and Installation

> For issues with release packages, see here; for building from source, see [BUILDING.en.md](BUILDING.en.md); for project introduction, see [README.en.md](README.en.md).

Please visit the [Releases](https://github.com/YuFeng926/OpenTune/releases) page to download the latest installation package.

## Windows
Run `OpenTune-<version>-Windows-x64-Setup.exe`: the Standalone, the VST3 plugin, the shared models and the VC++ runtime are installed in one pass.

The installer places the same plugin bundle in two locations, and both are required:

- `C:\Program Files\Common Files\VST3\OpenTune.vst3` — the VST3 entry point that every host loads.
- `C:\Program Files\Common Files\ARA\OpenTune.vst3` — the Cubase/Nuendo ARA service loads third-party ARA plug-ins that are missing from its built-in allow list only from this directory. A bundle in the VST3 directory alone is treated as a plain VST3 and never appears under Audio > Extensions.

For the portable ZIP, run `OpenTune.exe` and keep `models/`, `D3D12/` and the DLLs next to it. For a manual plugin install, copy the whole `OpenTune.vst3` folder into both directories above.

## macOS
There is one **Universal2** release for Intel Macs, native Apple Silicon, and DAWs running under Rosetta on Apple Silicon. The recommended download is `OpenTune-<version>-macOS-Universal2.pkg`; double-click it and follow the installer. The Standalone is installed in `/Applications`, and the VST3 and AU in the system-wide `/Library/Audio/Plug-Ins/VST3/` and `/Library/Audio/Plug-Ins/Components/` directories.

You can also download `OpenTune-<version>-macOS-Universal2.dmg`. Mount it and run **Install OpenTune.command** or **安装 OpenTune.command**; the script installs the Standalone in `/Applications` and the VST3 and AU in the current user's `~/Library/Audio/Plug-Ins/VST3/` and `~/Library/Audio/Plug-Ins/Components/` directories. The DMG also contains the `.app`, `.vst3`, and `.component` bundles for manual copying.

> ⚠️ The Standalone, VST3, and AU bundles are ad-hoc signed; the PKG itself has no Developer ID Installer signature or Apple notarization. Gatekeeper may block installation or first launch. If macOS blocks an app, choose **Open Anyway** in System Settings → Privacy & Security, or remove the quarantine flag from the app/plugin:
>
> ```bash
> xattr -rd com.apple.quarantine /Applications/OpenTune.app
> xattr -rd com.apple.quarantine "/Library/Audio/Plug-Ins/VST3/OpenTune.vst3"
> xattr -rd com.apple.quarantine "$HOME/Library/Audio/Plug-Ins/VST3/OpenTune.vst3"
> xattr -rd com.apple.quarantine "/Library/Audio/Plug-Ins/Components/OpenTune.component"
> xattr -rd com.apple.quarantine "$HOME/Library/Audio/Plug-Ins/Components/OpenTune.component"
> ```

## Runtime File Structure (Windows)

```
OpenTune/
├── OpenTune.exe
├── OpenTuneOnnxRuntime_1_24_4.dll ← ONNX Runtime (built-in DirectML)
├── DirectML.dll             ← DirectML runtime
├── D3D12/
│   ├── D3D12Core.dll        ← DirectX Agility SDK
│   └── D3D12SDKLayers.dll
├── models/
│   ├── fcpe.onnx            ← Pitch extraction model (FCPE)
│   └── hifigan.onnx         ← Vocoder model
└── docs/
    └── UserGuide.html
```

> The layout above is the ZIP portable distribution (models next to the executable).
> When installed with the installer, models live in `%ProgramData%\OpenTune\Models`
> and are shared by the Standalone and the VST3/ARA plugin; everything else is the
> same. A custom install directory does not affect model resolution (the resolver
> looks in the module directory first and falls back to the shared locations).
