# audiodg 普通 PCM 采集跟踪

> 本文记录历史版本的验证过程。文中对照探针及相关命令仅适用于旧版源码。

2026-12-30，在当前机器、当前 SAMSUNG 输出端点上完成实测。已实现普通 PCM 原生采集，并完成 Windows → Mac 游戏与浏览器同时播放验证。

## 实现及端到端验证（01:14–01:16）

本地程序在 `dist/ost/Gum-NativePCM/OST-Gum-Batch.exe`。启动时使用 Loopback 的完整采样指纹匹配三个不同音频周期，选定对应 limiter 实例，并把原生帧计数映射到 Loopback 的首采样时间线。随后停止并释放 Loopback 捕获客户端，继续独立管理端点静音与音量。实际状态确认 `pcm_capture=audiodg`、`native_pcm_matches=3`。

音频线程只向预分配队列复制数据，原生后台线程通过共享队列发布 PCM 与对象。普通 PCM 仍映射为 wire stream 1；游戏对象继续使用独立流。Float32 位值、静态声道类型、发送增益及 OST-L2/1 格式沿用原协议。校准后的时间戳按帧推进并缓慢跟踪设备/QPC 漂移，没有把 Hook 时刻直接当作首采样时间戳。

本机在不发送网络音频的实际源测试中，完成 250 包原生 PCM 和 253 包游戏对象处理。之后由用户重新连接 Mac，实际运行约两分钟，记录如下：

| 检查 | 结果 |
|---|---|
| Windows 原生 PCM 包 | 12618 |
| Windows PCM 总包（含启动校准） | 12640 |
| Windows 游戏对象包 | 12621 |
| 过期 PCM / 对象包 | 0 / 0 |
| 原生源退出、PCM 溢出、无效时钟 | 均为 0 |
| Mac L2 接收帧数 | 283817（对应诊断快照） |
| Mac 驱动丢包、序列缺口、无效帧、分片过期、重组驱逐、队列丢弃 | 均为 0 |
| Mac 无效 PCM / 输入截断 | 0 / false |
| Mac 播放欠载 / 溢出 / 播放跳帧 | 0 / 0 / 0 |
| Mac HAL 回调 | 实际 512 帧，mismatches=0 |
| Mac 最近统计周期双流最大偏差 | 28 帧，约 0.58 ms |

Mac 现有解析器无需修改。通过 SSH 读取了接收日志及源码，未修改 Mac 的程序或其现有源码改动。用户确认“游戏和浏览器两路都正常”，没有重复、失真或明显错位。

已通过的检查包括：原生 Hook x64 ABI、PCM 精确位复制（含负零）、声道拆分、静音包不重放旧数据、端点选择、三周期匹配、两种生产者先后顺序、切换时帧/quantum/QPC 连续、源重启与稳定 wire lane、对象生命周期、并发和有界队列、CRC 与分片批量发送、真实 Windows 引擎的原生采集与卸载。发送器自检及实际源测试均为 PASS。

本地证据在 `diagnostics/pcm-trace/windows-native-live.json`、`mac-native-live.log`、`native-audio-sessions.json`、`native-binary-sha256.json` 和 `diagnostics/native/object-test.txt`。Loopback 音频会话在切换后为 inactive，浏览器和游戏音频会话仍为 active。

实现对未知引擎版本保留图像/入口校验；原生源退出后回退 WASAPI，限幅器停止调用超过 500 ms 时重新探测；默认输出端点改变会停止会话，要求重新监听。本次端到端测试验证了当前设备和当前软件组合，尚未覆盖所有设备、系统更新及每一种重建/音量状态。

独立构建命令：

```powershell
$env:OST_OUTPUT='dist\ost\Gum-NativePCM'
cmd /c native2\gum\build.cmd
```

下面保留最初定位过程及对照数据。

## 已验证的采集位置

| 项目 | 实测结果 |
|---|---|
| 进程 | `audiodg.exe`，PID 21740 |
| 模块 | 系统 `audioeng.dll` |
| 模块 SHA-256 | `8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc` |
| 函数 | `CAudioLimiter::APOProcess` |
| 完整符号 | `?APOProcess@CAudioLimiter@@UEAAXIPEAPEAUAPO_CONNECTION_PROPERTY@@I0@Z` |
| RVA | `0x7f60`，必须加运行时模块基址 |
| 采集时机 | 函数进入时，读取输入连接；此时尚未执行限幅处理 |
| 格式 | 48 kHz、Float32、8 个交错声道；这是端点格式，不代表浏览器内容本身是 7.1 |
| 每包 | 480 帧，即 10 ms，15360 字节 |
| 本次目标实例 | `0x1f39c16bae0`，仅供对应诊断记录核对，禁止写死 |

当前版本 x64 ABI：`args[0]` 为 APO RT 接口，`args[1]` 为输入连接数，`args[2]` 为输入连接指针数组，`args[3]` 为输出连接数，`args[4]` 为输出连接指针数组。

输入连接 `APO_CONNECTION_PROPERTY` 中，`+0` 为音频缓冲区指针，`+8` 为有效帧数，`+12` 为缓冲区标志，`+16` 为签名。实测签名 `0x41435053`，有效音频标志为 1；静音标志为 2 时不得读取旧缓冲区当作有效音频。帧数、声道数、格式和地址均需要校验。

对该版本的基本 APO，RT 接口 `this+0x48/+0x4c/+0x50/+0x54` 分别缓存声道数、每个样本容器字节数、有效位数、浮点采样率。它们是私有布局，只能在匹配模块版本并验证代码后使用。空间渲染器使用另一套布局，输出还可能是编码传输，不能套用此布局解析。

## 路径与对照结果

跟踪到的缓冲区关系为：浏览器会话和系统提示音会话分别进入 meter、volume、mixer，汇入共同混音缓冲区；共同混音再分到渲染路径和 Loopback 路径。渲染路径依次经过 meter、volume、limiter 和 `CAdaptiveSpatialAudioRenderer::APOProcess`。浏览器音频进程 PID 为 23788；触发系统提示音后，系统声音会话从 inactive 变为 active，并出现对应的新源缓冲区。

在源级 mixer 上过早读取可能只有某个应用的声音。实测叠加提示音期间，浏览器源数据和 Loopback 的指纹出现差异，但完整混音及 limiter 输入与 Loopback 一致，因此优先选择完整混音后的入口。

诊断先检查全部候选，随后只保留 limiter Hook 重测，以减少探针本身的影响。原始音频未落盘；使用每 16 帧的 FNV-1a 32 位指纹，并比较完整 480 帧包的 30 个连续指纹。排除全零块和参考采集启动、退出边界后：

| 场景 | 完整包匹配 | 16 帧块匹配 | Loopback 读取比 Hook 晚：中位数 / p95 |
|---|---|---|---|
| 浏览器播放 | 369 / 369 | 11070 / 11070 | 0.6224 / 1.1780 ms |
| 浏览器 + 系统提示音 | 403 / 403 | 12090 / 12090 | 0.6406 / 1.1248 ms |

以上是指纹一致性验证，并非保存原始 PCM 后逐字节复核。时差是同一包在两个采集位置被观察到的时间差，包含诊断代码和线程调度的影响，不是正式实现的端到端延迟收益。两边仍使用 480 帧引擎周期，不能据此声称可减少完整的 10 ms 周期。

整个测试期间输出端点保持静音，音量标量前后均为 `0.7400000095367432`。诊断 Hook 已卸载，原 audiodg PID 和发送器继续运行。对象采集 DLL 在进程内，但本次没有验证非空空间对象播放时的行为。

本地诊断摘要（git 忽略的 `diagnostics/` 目录；清理时已删除原始指纹批次和临时脚本）：

- `diagnostics/pcm-trace/trace.json`：第一轮调用及缓冲区关系。
- `diagnostics/pcm-trace/compare.summary.json`：多候选对照摘要。
- `diagnostics/pcm-trace/limiter.summary.json`：缩小到 limiter 输入后的复测摘要。
- `diagnostics/pcm-trace/game-browser2.summary.json`：游戏与浏览器同时运行的对照摘要。

第一轮 trace 中空间渲染器的两个私有字段曾被按反向顺序标记为 channels/bytes；该条格式标签不能使用。普通 APO（含 limiter）的格式不受影响，结论及表格仅使用验证过的 limiter 格式。后续工具已修正空间输入字段顺序，空间输出不按 PCM 采样。

## 最初实施清单与后续覆盖范围

1. 已完成原生 PCM 生产者、预分配队列及后台发布；正式路径不使用 Python/JavaScript。
2. 已通过启动匹配选择本次端点，未写死实例地址；遇多个 audiodg 仍沿用拒绝注入策略。
3. 已验证 PCM 与真实非空游戏对象的独立发送和 Mac 播放，用户确认两路听感正常。
4. 已保留原有音量与增益处理；本次实测为 74% 静音状态，其他设备和全部音量组合尚未逐一实测。
5. 已实现首采样时间校准、帧计数映射和缓慢漂移校正；普通连接仍不按 V2 结构解析。
6. 已完成自检、有界队列和卸载验证；默认端点变化采用停止重连，更多设备与系统版本仍需后续覆盖。

## 复测工具

新增工具位于 `tools/audio/`，依赖 `frida`、`pefile`、`pycaw`，本次依赖只装到 `%TEMP%\ost-audio-inspect`。Python 采集器必须在管理员终端运行；它启用当前进程的调试权限，校验系统镜像与 Hook 入口，限时采样后卸载，不更改音频数据或音量。

Loopback 指纹参考程序由 `loopback_fingerprint.cpp` 编译到 `build/native/loopback-fingerprint.exe`；使用项目现有 Windows C++ 头文件和链接库，不替换发行程序。

```powershell
cmd /c tools\audio\build_probe.cmd
python tools/audio/trace_pcm.py --seconds 4 --compare-loopback --targets limiter --input-only --output diagnostics/pcm-trace/retest.json
python tools/audio/analyze_pcm_trace.py diagnostics/pcm-trace/retest.json
```

默认会触发一次系统提示音；`--no-beep` 可跳过。JavaScript 还有独立卸载定时器。工具限制为本报告中的确切 audioeng 哈希，系统版本改变后需要重新核对私有 ABI。
