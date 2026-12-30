# OmniStage Windows · v1.4.0

通过 Thunderbolt 直连，把 Windows 的 PCM 音频和游戏空间对象实时发送给 Mac。Windows 端使用原生 C++ 采集与 Npcap 批量发送，运行时无需 Python。

**[下载 Windows x64 运行包](https://github.com/Tianyulife/OmniStage-Windows/releases/download/v1.4.0/OmniStage-Gum-x64.zip)** · [安装与使用](docs/使用说明.md) · [发布说明与校验文件](https://github.com/Tianyulife/OmniStage-Windows/releases/tag/v1.4.0) · [Mac 接收端项目](https://github.com/Tianyulife/OmniStage-Mac#安装与连接)

Windows v1.4.0 请配套使用 [Mac v0.5.0（下载 DMG）](https://github.com/Tianyulife/OmniStage-Mac/releases/download/v0.5.0/OmniStage-Mac-0.5.0-arm64.dmg)。Mac v0.5.0 会拒绝旧版发送端。仍使用 Windows v1.3.0 时，请保留 [Mac v0.4.0](https://github.com/Tianyulife/OmniStage-Mac/releases/tag/v0.4.0)。

## 快速连接

1. 在 Windows 安装 [Npcap](https://npcap.com/)，用支持雷电网络的线缆直连两台电脑。默认播放设备使用 48 kHz Float32 共享模式。
2. 退出旧发送端，将 ZIP 完整解压到新目录。启动 **`OST-Gum-Batch.exe`**，选择雷电接口。首次测试可关闭游戏对象模式，先验证普通 PCM。
3. 在 Mac（Apple Silicon、macOS 14+）选择默认输出设备，打开接收端，选择对应雷电接口并授权连接。Windows 核对接收端 MAC 地址后，点击“确认连接并发送”。
4. 需要空间对象时，停止监听，启用游戏对象模式后重新监听。播放支持空间音效的内容，确认界面显示“空间对象 + PCM”。

本版 PCM 和对象采集组件绑定 Windows `audioeng.dll` 10.0.26100.10248，具体校验值见[使用说明](docs/使用说明.md)。不匹配时两种模式都无法采集。只在可信直连设备上发送获授权的音频。

## v1.4.0 共享回调时钟

PCM 和游戏对象都来自 audiodg，直接发送各自的回调入口时间。关闭对象模式后只发送 PCM。Mac v0.5.0 按 `audiodg-callback-v1` 对齐两路音频，取消对象先到时最多 15 ms 的额外等待，保留播放缓冲和设备时钟漂移补偿。详见[版本说明](docs/releases/v1.4.0.md)。

同一声道数的多个输出设备可能无法区分。请只在目标设备播放，发现多个匹配音源时程序会暂停 PCM。仅在可信的雷电直连设备间使用。

## 从源码构建

使用 Windows x64、MSVC C++20、Windows SDK 和 PowerShell 7。在 x64 开发者命令提示符中进入仓库根目录，先退出正在运行的发送端。

1. 运行 `pwsh -File native2\gum\setup.ps1` 准备 Frida 17.31.0 开发包。已有对应开发包可跳过。
2. 运行 `native2\gum\build.cmd` 构建和测试采集组件及批量发送端。默认输出位于 `dist\ost\SharedClock`，可用 `OST_OUTPUT` 指定其他目录。
3. 若仅修改发送端且已有配套采集组件和生成的哈希头文件，运行 `native2\gum\build_sender.cmd`。
4. 完整构建并提交源码后，在干净工作区运行 `pwsh -File native2\gum\package.ps1`。发布文件输出至 `dist\releases\v1.4.0`。

开发者如需重新链接采集组件，可下载 [重链接材料](https://github.com/Tianyulife/OmniStage-Windows/releases/download/v1.4.0/OmniStage-Gum-Relink-x64.zip)。详见[第三方许可说明](native2/gum/THIRD-PARTY.md)。
