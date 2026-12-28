# OmniStage Windows

用雷电直连把 Windows 普通 PCM 和游戏空间音频对象发送给 Mac，在接收端完成空间渲染。支持 48 kHz Float32、声床、动态对象、位置和增益。

**[下载 Windows x64 发送端](https://github.com/Tianyulife/OmniStage-Windows/releases/latest/download/OmniStage-Compat2-x64.zip)** · [Release 和 SHA-256](https://github.com/Tianyulife/OmniStage-Windows/releases) · [Mac 接入说明](MAC-L2-接入说明.md)

**[下载 Mac 接收端 v0.1.0](https://github.com/Tianyulife/OmniStage-Mac/releases/download/v0.1.0/OmniStage-Mac-0.1.0-arm64.dmg)** · [Mac 项目与最新版本](https://github.com/Tianyulife/OmniStage-Mac)

Mac 端需要 Apple Silicon 和 macOS 14 或更高版本。打开 DMG，将应用拖入「应用程序」。该版本未经 Apple 公证，首次启动可能被系统拦截。仓库中的 Python 脚本仅验证收包，播放请使用 Mac 应用。

## 准备设备

- Windows x64 安装 [Npcap](https://npcap.com/)，默认播放设备支持 48 kHz Float32 共享模式。
- 使用 Thunderbolt 线缆直连，确认两端出现雷电网络接口。普通 USB-C 充电线、Wi-Fi 和普通以太网不适用。
- 游戏对象模式需要游戏和 Windows 空间音效支持。兼容采集器使用 Frida 读取 Windows 音频引擎中的对象，依赖匹配的系统版本。仅用于获授权的设备及音频，遵守游戏规则。

## 第一次播放

1. 解压 OmniStage-Compat2-x64.zip，保留两个 EXE 在同一目录。无需另装 Python。若 HDMI 设备无法解码输出格式，请先将显示器机身静音。
2. 在 Windows 选择默认播放设备。需要游戏对象时打开受支持的空间音效。双击 OST-Compat.exe，核对管理员授权提示。程序自动监听，修改网卡或模式前先点「停止」，修改后点「开始监听」。
3. 在 Mac 接收器选择对应雷电接口并连接。在 Windows 核对对方 MAC 地址，点「确认连接并发送」。无需设置 IP、端口或配对码。
4. 低音量测试立体声，再进入游戏。发送滑块控制 Windows 主音量，显示实测 dB。首次沿用当前音量，以后记住滑块和独立静音。取消发送静音不会打开 HDMI。
5. 点「停止」恢复设备原音量并保留静音。如需本机播放，先检查音量和输出格式，再手动解除静音。

## 排查问题

| 现象 | 检查项 |
|---|---|
| 等待 Mac 连接 | 核对雷电网络驱动、Npcap 和两端接口。旧 TCP 接收器无法连接。 |
| 已连接但无声 | 检查发送静音、滑块、Mac 接收器和输出设备音量。关闭游戏对象模式测试 PCM。 |
| 对象源不匹配 | 使用同一发行包内的两个 EXE。系统更新可能影响兼容性。 |
| 延迟或断开 | 查看 %LOCALAPPDATA%\SpatialObjectSender\Native2 下的 native.status.json 与 disconnect.jsonl。界面延迟不含 Mac 播放缓冲。 |

## 传输和隐私

OST-L2/1 使用原始以太网帧，EtherType 0x88B5，载荷为 OST/2。Float32 样本不压缩，静音时发送零样本。协议没有加密、密码认证或音频重传，仅在可信设备间直连使用。发送内容可能包含系统提示音及其他应用的声音。

## 开发

在 Visual Studio x64 开发者命令提示符中使用 MSVC C++20 和 Windows SDK，进入仓库根目录。

~~~bat
native2\build.cmd
dist\ost\Native2\OST-Native.exe --preflight
~~~

OST-Native.exe 可独立发送 PCM，支持应用主动提交对象。OST-Compat.exe 游戏模式另需将对应 Release 的 OST-ObjectSource.exe 放在同一目录，程序会核对 SHA-256。自检报告在 diagnostics\native。

- [发送端设计、性能指标与故障恢复](native2/README.md)
- [下载 C++ SDK 与原生发送端](https://github.com/Tianyulife/OmniStage-Windows/releases/latest/download/OST-Scene-SDK-x64.zip) · [SDK 用法](docs/SDK.md)
- [Mac 收包、重组和验证](MAC-L2-接入说明.md)

native2 是当前 Windows C++ 发送端。native/source.py、native/ingress.cpp 和根目录的 Python 模块用于兼容对象源及测试。早期 TCP 模块仅用于兼容代码和测试。Windows x64 Python 开发环境安装 requirements.txt 和 PyInstaller 后，可用 native\build_source.cmd 构建对象源。自行构建的摘要可能不同。Python 测试命令为 python -B -m unittest discover -q。

兼容包使用 [Python](https://www.python.org/psf/license/)、[Frida](https://github.com/frida/frida)、[frida-python](https://github.com/frida/frida-python)、[zeroconf](https://github.com/python-zeroconf/python-zeroconf)、[ifaddr](https://github.com/ifaddr/ifaddr) 和 [PyInstaller](https://github.com/pyinstaller/pyinstaller)，第三方许可见各上游项目。Npcap 需单独安装。
