# OmniStage Windows

通过雷电直连，将 Windows 普通 PCM 和游戏空间音频对象发送到 Mac，由 Mac 接收端完成渲染和播放。支持 48 kHz Float32、静态声床，以及动态对象的 PCM、位置、增益和生命周期。

**[下载 Windows x64 全原生发送端](https://github.com/Tianyulife/OmniStage-Windows/releases/latest/download/OmniStage-Gum-x64.zip)** · [使用说明](docs/使用说明.md) · [Release 与 SHA-256](https://github.com/Tianyulife/OmniStage-Windows/releases/latest)

**[下载 Mac 接收端 v0.1.0](https://github.com/Tianyulife/OmniStage-Mac/releases/download/v0.1.0/OmniStage-Mac-0.1.0-arm64.dmg)** · [Mac 项目](https://github.com/Tianyulife/OmniStage-Mac)

Mac 接收端需要 Apple Silicon、macOS 14 或更高版本，使用原来的 OST-L2/1 接收程序即可。该 Mac 版本未经 Apple 公证，首次启动可能被系统拦截。

## v1.1.0 更新

- 游戏对象采集改为 C++、frida-core 和 frida-gum，运行不需要 Python、JavaScript 或单独安装 Frida。
- 采集线程使用事件唤醒与 MMCSS Audio 调度，增加队列空间通知、分段延迟统计和缓冲余量，优化元数据封装、内存复制与 CRC。
- 保持 OST-L2/1、OST/2 和原 Mac 接收端兼容。普通 PCM 继续通过 WASAPI 采集。
- 本机会话采样中，对象渲染开始到提交网卡的 P95 从约 16.15 ms 降到约 1.82–2.31 ms；这不是包含 Mac 缓冲与扬声器播放的端到端延迟，也不保证其他设备达到相同结果。[验证记录](native2/gum/PERFORMANCE.md)

## 准备设备

- Windows x64，安装 [Npcap](https://npcap.com/)，默认播放设备支持 48 kHz Float32 共享模式。
- 用支持雷电网络的 Thunderbolt 线缆直连两台电脑，确认两端出现可用的雷电网络接口。普通 USB-C 充电线、Wi-Fi 和普通以太网不适用本项目的发送模式。
- 游戏对象模式需要游戏和 Windows 空间音效支持。**v1.1.0 预编译包绑定 `audioeng.dll` 10.0.26100.10248**，SHA-256 为 `8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc`。其他映像会拒绝采集对象；系统更新后需重新适配。普通 PCM 模式不需要这项对象引擎匹配。
- 对象采集仅用于获授权的设备及音频，并遵守游戏规则。

## 第一次播放

1. 完整解压 `OmniStage-Gum-x64.zip`。将 `OST-Gum.exe`、`OST-GumSource.exe` 和 `OST-Capture.dll` 保留在同一目录，不要与旧包混用。升级前先停止并退出旧发送端。
2. 在 Windows 选择默认播放设备。需要游戏对象时开启受支持的空间音效。若 HDMI 设备不能解码当前输出格式，请保持显示器机身静音。
3. 双击 `OST-Gum.exe`，核对管理员授权提示。选择雷电网卡，勾选“游戏对象 + PCM（C++ / Frida Gum 原生采集）”。程序自动监听；修改网卡或模式前先点“停止”，修改后再点“开始监听”。
4. Mac 启动原来的接收程序，选择对应雷电接口并连接。Windows 核对对方 MAC 地址后点“确认连接并发送”。无需设置 IP、端口或配对码。
5. 先低音量测试普通 PCM，再进入游戏。发送滑块控制 Windows 主音量，显示实测 dB；Mac 播放音量独立。发送静音只影响传输样本，不会解除 HDMI 静音。
6. 停止后恢复 Windows 设备原音量并保持静音。如需本机播放，先检查音量和输出格式，再手动解除静音。

## 排查问题

| 现象 | 检查项 |
|---|---|
| 等待 Mac 连接 | 核对雷电网络接口、Npcap 和 Mac 接收程序。早期 TCP 接收器无法连接。 |
| 已连接但无声 | 检查发送静音、滑块和 Mac 输出。关闭游戏对象模式可单独测试 PCM。 |
| 对象源不匹配或已退出 | 三个文件须来自同一发行包；核对 audioeng.dll 版本、空间音效和管理员权限。退出后通常回退 PCM，恢复对象需停止并重新监听。 |
| LFE 一直无声 | 发送端支持独立 LFE（类型 16），但只发送原有内容，不自动从其他声道提取低频。源 LFE 为零时，Mac 的独立 LFE 无声是正常情况。低音炮的分频和低音管理在接收端或播放设备设置。 |
| 延迟或断开 | 查看 `%LOCALAPPDATA%\SpatialObjectSender\Native2` 内的 `native.status.json`、`native-gum-source.log` 和 `disconnect.jsonl`。Windows 延迟统计不含 Mac 播放缓冲。 |

## 传输与隐私

OST-L2/1 使用原始以太网帧，EtherType 0x88B5，载荷为 OST/2。Float32 样本不压缩，发送静音时使用零样本。协议没有加密、密码认证或音频重传，仅在可信设备间直连使用。发送内容可能包含系统提示音及其他应用声音。

## 开发与历史版本

新采集版需要 PowerShell 7、MSVC x64 C++20 和 Windows SDK。在仓库根目录执行：

```powershell
pwsh -NoProfile -File native2/gum/setup.ps1
native2\gum\build.cmd
dist\ost\Gum-Optimized\OST-GumSource.exe --preflight
```

setup 下载并校验固定版本 Frida 17.31.0 官方 devkit。构建会执行原生 Hook、事件唤醒、并发、CRC 兼容性与独立进程注入测试；产物位于 `dist/ost/Gum-Optimized`。`--preflight` 只校验对象引擎和 DLL，不安装 Hook。[构建与采集限制](native2/gum/README.md)

- [发送端设计、性能指标和故障恢复](native2/README.md)
- [Mac 收包协议与验证](MAC-L2-接入说明.md)
- [C++ SDK 文档](docs/SDK.md) · [v1.0.0 SDK 下载](https://github.com/Tianyulife/OmniStage-Windows/releases/download/v1.0.0/OST-Scene-SDK-x64.zip)
- [v1.0.0 Python / Frida 兼容版](https://github.com/Tianyulife/OmniStage-Windows/releases/download/v1.0.0/OmniStage-Compat2-x64.zip)

`native2/build.cmd` 仍可构建 `OST-Native.exe`（WASAPI PCM 与应用主动提交对象）和旧兼容发送端。`native/source.py`、`native/ingress.cpp` 与根目录 Python 模块保留用于旧对象源及测试。Windows Python 开发环境安装 `requirements.txt` 后，可运行 `python -B -m unittest discover -q`。

新版使用 Frida 官方 core/gum devkit，发行包附第三方许可和来源说明；开发者可下载同一 Release 的重链接材料包。Npcap 单独安装，不随包分发。
