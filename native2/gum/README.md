# C++ / Frida Gum 原生采集

优化版构建后的入口是 `dist/ost/Gum-Optimized/OST-Gum.exe`。同目录保留 `OST-GumSource.exe` 和 `OST-Capture.dll`，三个文件必须来自同一次构建。运行不需要 Python、JavaScript 或单独安装 Frida。旧 `dist/ost/Gum` 目录保留用于对照；优化版共享内存 ABI 已升级，请勿混用两个目录中的文件。

数据路径：`audiodg → C++ Gum Hook → 预分配的分域缓冲 → DLL 写入线程 → 原有共享内存 → C++ 发送端 → OST-L2/1 → Mac`。普通 PCM 继续由 WASAPI 采集；对象路径采集每个对象的原始 Float32 PCM、来源标识、类型、坐标、增益与生命周期。传输格式保持 OST/2。

在项目根目录，用 PowerShell 7 和 MSVC x64 工具链执行：

```powershell
pwsh -NoProfile -File native2/gum/setup.ps1
native2\gum\build.cmd
dist\ost\Gum-Optimized\OST-GumSource.exe --preflight
```

setup 固定使用 Frida 17.31.0 的官方 Windows x64 core/gum devkit，下载后核对固定 SHA-256。构建沿用 `native2/build.cmd` 的 VS2026 工具链路径。首次需要网络，后续可使用已验证的本地 devkit。Frida 的许可和第三方许可见 [Frida 上游](https://github.com/frida/frida/tree/17.31.0)；发布时需随包提供适用的许可证。

构建脚本先执行以下验证，失败即停止：

- 在测试程序中安装真实 Gum Hook，验证 x64 参数、对象字段、PCM 位级一致性、空 PCM、元数据延续、重置、失败 HRESULT、队列满、8 域并发和缓存复用。
- 创建独立测试进程，仅加载系统 audioeng.dll，验证原生 DLL 注入、句柄复制、映像与入口校验、Hook 安装、停止、卸载和目标存活。测试不连接 audiodg，不采集系统声音，也不使用网络接口。
- 性能和回归测试验证 IEEE CRC-32 的长度及非对齐输入兼容性、事件唤醒、队列满后空间通知、发布时间戳、碰撞缓存删除，并报告合成数据耗时。

`--preflight` 只核对系统音频引擎与采集 DLL，不安装 Hook。开始真实采集时，界面按现有流程申请管理员权限；源控制器要求唯一 audiodg 进程并核对其路径和 x64 架构。句柄由控制器复制到目标进程，不修改共享内存的全局访问权限。

目前只允许仓库原采集器已核对的两个 audioeng.dll SHA-256：Windows 10.0.26100.9974 与 10.0.26100.10248。每次构建固定绑定本机已核对的映像，运行时再次检查映像哈希及全部 Hook 入口的 16 字节。系统更新后不自动猜测偏移；需要重新核对符号、布局再适配。

每周期最多 2048 帧、64 对象，最多 8 个渲染域。每域预分配 8 个周期缓冲，增加短暂调度停顿的容忍度；缓冲不会刻意攒满，发送前的 50 ms 过期检查继续生效。位置和增益状态使用固定容量哈希表；回调不做堆分配、JSON、文件或网络操作。已有域使用共享短临界区，新建和退出才独占；PCM 在 Hook 入口复制，成功返回后才提交。多个音频线程由独立写入线程汇入原有 SPSC 队列。队列持续积压、未知布局、扩展元数据、读取异常或失败返回值都会停止对象源，发送端沿用 PCM 回退行为，恢复对象需停止并重新监听。

优化版在渲染周期结束、流退出和错误时直接通知写入线程；共享队列空间释放也发出通知。写入线程使用 MMCSS Audio 调度，通过事件等待工作、空间、停止和父进程退出，不再使用 1 ms 定时轮询。只复制有效的对象元数据和 PCM；对象状态删除后回移哈希碰撞链，避免长期对象更替累积墓碑。发送端直接向复用字符串写入 JSON 数值，减少临时字符串；分片使用 slicing-by-eight IEEE CRC-32，保持原 CRC、多段 SHA-256 与 PCM 位级校验格式。

`native.status.json` 中 `capture_dispatch_ms` 测量采集完成到发布共享队列，`shared_queue_ms` 测量发布到发送端取出，`capture_to_dequeue_ms` 仍为这两段的总耗时。Mac 播放缓冲不计入这些指标。

正常停止先撤销 Hook，再等待所有在途回调结束，最后卸载 DLL。源进程退出会触发目标内的父进程句柄；发送端退出由控制器检测并发出停止事件。不会强行卸载仍有回调执行的 DLL。

源日志：`%LOCALAPPDATA%\SpatialObjectSender\Native2\native-gum-source.log`。`error` 数字对应 `capture.hpp` 中的 `Error`，包括映像、入口、Hook、内存、布局、调用顺序、属性、提交、扩展元数据、队列容量和状态容量错误。

已完成本机 Windows → Mac 实际传输、对象类型与 PCM 旁路统计；优化后会话中对象渲染到提交网卡的 P95 约 1.82–2.31 ms。不同场景并非受控对照，也未测量 Mac 内部播放延迟。长期稳定性、动态对象位置及其他游戏和系统版本仍需继续验证。详见 [性能记录](PERFORMANCE.md) 和 [用户使用说明](../../docs/使用说明.md)。

v1.1.0 预编译包只绑定 10.0.26100.10248 对应的映像哈希；源码构建允许上面两个已核对映像，但每次生成的二进制仍只绑定构建机器上的那一个。第三方许可随发行包提供，见 [THIRD-PARTY.md](THIRD-PARTY.md)。
