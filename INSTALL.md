# 下载与安装

> 安装发布包遇到问题看这里；从源码构建请看 [BUILDING.md](BUILDING.md)，项目介绍见 [README](README.md)。

请前往 [Releases](https://github.com/YuFeng926/OpenTune/releases) 页面下载最新安装包。

## Windows
运行 `OpenTune-<version>-Windows-x64-Setup.exe` 安装：独立版、VST3 插件、共享模型与 VC++ 运行库一次装好。

安装器把同一份插件 bundle 投放两处，两处缺一不可：

- `C:\Program Files\Common Files\VST3\OpenTune.vst3` —— 所有宿主按 VST3 加载的入口。
- `C:\Program Files\Common Files\ARA\OpenTune.vst3` —— Cubase/Nuendo 的 ARA 服务只从这个目录加载不在其内置白名单里的第三方 ARA 插件。只放 VST3 目录时，Cubase 会把 OpenTune 当作普通 VST3，不会出现在「音频 > 扩展」里。

便携版解压后直接运行 `OpenTune.exe`，需保持 `models/`、`D3D12/`、DLL 文件与 exe 同目录。手工部署插件时，把整个 `OpenTune.vst3` 文件夹复制到上面两个目录。

## macOS
发布包只有一个 `Universal2` 架构，适用于 Intel Mac、Apple Silicon 原生运行，以及 Apple Silicon 上通过 Rosetta 运行的 DAW。优先下载 `OpenTune-<version>-macOS-Universal2.pkg`，双击并按提示安装：Standalone 安装到 `/Applications`，VST3 和 AU 分别安装到系统级 `/Library/Audio/Plug-Ins/VST3/` 和 `/Library/Audio/Plug-Ins/Components/`。

也可下载 `OpenTune-<version>-macOS-Universal2.dmg`。挂载后双击 **安装 OpenTune.command** 或 **Install OpenTune.command**；脚本将 Standalone 放入 `/Applications`，并将 VST3、AU 分别放入当前用户的 `~/Library/Audio/Plug-Ins/VST3/` 和 `~/Library/Audio/Plug-Ins/Components/`。DMG 也包含 `.app`、`.vst3` 和 `.component`，可手动复制安装。

> ⚠️ Standalone、VST3 和 AU 目前为 ad-hoc 签名；PKG 本身未做 Developer ID Installer 签名或 Apple 公证。首次安装或启动可能被 Gatekeeper 拦截。若 macOS 阻止打开，可在「系统设置 → 隐私与安全性」选择仍要打开，或清除应用/插件的隔离标志：
>
> ```bash
> xattr -rd com.apple.quarantine /Applications/OpenTune.app
> xattr -rd com.apple.quarantine "/Library/Audio/Plug-Ins/VST3/OpenTune.vst3"
> xattr -rd com.apple.quarantine "$HOME/Library/Audio/Plug-Ins/VST3/OpenTune.vst3"
> xattr -rd com.apple.quarantine "/Library/Audio/Plug-Ins/Components/OpenTune.component"
> xattr -rd com.apple.quarantine "$HOME/Library/Audio/Plug-Ins/Components/OpenTune.component"
> ```

## 运行时文件结构（Windows）

```
OpenTune/
├── OpenTune.exe
├── OpenTuneOnnxRuntime_1_24_4.dll ← ONNX Runtime (内置 DirectML)
├── DirectML.dll             ← DirectML 运行时
├── D3D12/
│   ├── D3D12Core.dll        ← DirectX Agility SDK
│   └── D3D12SDKLayers.dll
├── models/
│   ├── fcpe.onnx            ← 音高提取模型 (FCPE)
│   └── hifigan.onnx         ← 声码器模型
└── docs/
    └── UserGuide.html
```

> 上表为 ZIP 便携版布局（模型与 exe 同目录）。用安装器安装时，模型统一放在
> `%ProgramData%\OpenTune\Models`，由独立版与 VST3/ARA 共用一份；其余文件结构相同。
> 自定义安装目录不影响模型解析（按"自带目录优先、共享目录兜底"顺序查找）。
