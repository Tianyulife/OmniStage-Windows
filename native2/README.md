# OmniStage Native 2 x64

## 选择程序

- `dist/ost/Gum-Optimized/OST-Gum.exe` 是 v1.1.0 的 C++ / Frida Gum 原生采集版，配套原生 EXE 和 DLL，不依赖 Python 或 JavaScript。已完成本机 Windows → Mac 实际传输与 PCM 统计；构建、验证范围和引擎绑定见 [原生采集说明](gum/README.md)，操作步骤见 [使用说明](../docs/使用说明.md)。
- 现有游戏（鸣潮、GTA 等）双击 OST-Compat.exe，旁边保留已校验的 OST-ObjectSource.exe。对象源仍内置 Python 和 Frida，无需安装 Python。发送端用 C++。关闭游戏对象模式后不加载对象源。
- OST-Native.exe 是独立 C++ 程序，构建和运行不需要 Python。自动采集默认 Windows 设备的 WASAPI PCM。独立对象只来自主动接入 SDK 的程序。现有游戏没有接入这个接口，无法直接得到它们的独立对象。
- 两版保持 OST-L2/1 和 OST/2 数据格式，使用已安装的 Npcap 和直连雷电网卡。本次发行包仅包含游戏兼容版和配套对象源。

## 使用

1. Samsung 保持机身静音。启动后自动监听，若需调整模式或网卡先点停止，调整后点开始监听。
2. Mac 开启原来的接收程序。检查对方 MAC 后点确认连接并发送。首次使用默认设备当前音量，以后记住发送音量和独立静音。连接前滑块预设百分比，确认发送后先静音默认输出，再应用滑块设置。Windows 主音量行显示设备实测 dB，发送静音或滑块为零时发送全零样本（−∞ dB）。取消发送静音不解除 HDMI 静音。Mac 音量独立。停止、正常退出、断线或切换设备时恢复原音量并保持静音。设备物理拔出或进程被强制结束时无法即时恢复，原值按设备保存在当前用户注册表中。下次使用同一设备发送并正常停止后再恢复。取消静音前请检查音量。
3. 测试切换时，依次播放普通 PCM、进入空间游戏、返回普通 PCM，重复数次。观察 Mac 是否出现 Invalid stream lifecycle。连接内最多并发 8 条流，音源结束时释放内部映射，传输流仅在整个会话结束时关闭。
4. 比较版本时使用同一游戏场景、对象数、Mac 播放缓冲和接口，稳定播放至少 45 秒。发送统计不含 Mac 处理和扬声器播放。

## 积压与断线恢复

- 普通 PCM 等待匹配对象的时间根据周期调整，在 12 至 30 ms 之间。达到 8 槽即允许独立发送。常规 480 帧周期等待上限为 30 ms，实际调度可能推迟。
- 发送前丢弃超过时限的记录。已开始发送的记录不因 50 ms 截止时间而主动截断。网络或驱动故障仍可导致丢包。
- 对象源运行中退出时切换到 PCM。需要恢复空间对象时停止并重新监听，再由 Mac 重连并确认。
- 心跳接受 3 秒内仍有效的待确认请求。对端主动退出或超过 3 秒未收到有效心跳仍会断开。
- 超出 8 条并发流的周期会跳过，空出位置后允许恢复。超过 64 个对象时普通声道可使用独立流。

## 诊断

新增 expired_before_send（发出前超时）、finished_over_budget（已完整提交但超时）、pcm_high_water（消费端观察到的 PCM 深度）、pcm_fallbacks（切回 PCM 次数）、capacity_skips（超并发限制）、source_exits（对象源退出）。encode_to_first_fragment_ms 计入元数据、记录封装和首片准备。fragment_send_ms 包含后续分片、网卡提交和累计校验。

打开 %LOCALAPPDATA%\SpatialObjectSender\Native2。native.status.json 每半秒更新，延迟显示最近最多 4096 个周期的 P95 和峰值。无样本时不代表零耗时。

- capture_to_dequeue_ms 从对象源 capture_qpc 到发送端读出共享内存，含上游分发和排队，不含合并、编码和写网卡。普通 PCM 不计入。
- shared_queue_ms 是发布到读出的等待时间，仅原生 SDK 上报。兼容对象源缺少发布时间，samples 为 0。
- render_pass_ms 是渲染开始到对象采集时间。object_render_to_send_ms 仅统计带对象源的周期。render_to_send_ms 包括 PCM 回退和对象周期。
- disconnect.jsonl 按会话追加停止原因、阶段、心跳与对象距结束时间、溢出和超时计数。超过 4 MiB 保留一份上一代文件。正常停止为 user_stop。无法得知 Mac 内部异常文本时需对照 Mac 日志。进程被强制结束可能没有最后一条日志。
- 兼容对象源的丢弃数仍看上级目录 native-source.json 的 local_drops。native_rejected 只记录原生生产者队列满时未获槽位的次数。

## C++ 对象输入

使用 SDK 下的头文件，MSVC x64 C++20，定义 OST_PURE。发送方确认后，由同一个 Windows 用户的可信应用在非实时线程构造一个 ObjectPublisher。仅允许单个生产者。停止时检查 stopped()，销毁旧实例后再连接新会话。示例见 native2/tests.hpp 的 testProducer。

begin() 直接返回预分配的槽位，返回空时跳过本次提交。captured 已填入 QPC，qpc 填渲染起点的 QueryPerformanceCounter 原始计数。stream 从 1 开始，quantum 和 frame 分别为周期序号和起始帧。每周期 frames 为 1 到 2048，count 不超过 64，合并 PCM 后也不得超过 64。每个对象完整设置 Object，type 为单个位，1 表示动态对象，flags 位值 1、2、4、8 依次表示创建、增益、坐标和结束。pcm 是按对象连续排列的 48 kHz Float32 原始位，每对象 frames 个样本。写完调用 publish()，放弃则调用 cancel()。结束音源提交 frames 和 count 同为 0 的槽位。

## 构建和验证

项目根目录执行 native2\build.cmd。兼容源使用已保留的二进制文件，摘要见 source_hash.hpp。两个 EXE 均可带 --preflight 参数执行本地自检，报告在工作目录 diagnostics\native。独立版还执行双进程合成数据测试。开发用的旧版协议解码器和 verify_switch.py 仅用于交叉验证，非原生程序的构建或运行依赖。


