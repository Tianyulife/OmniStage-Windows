# C++ 空间对象输入

应用主动提交混音前的对象，不会自动采集其他应用。只配合 OST-Native.exe 使用。先确认连接并开启原生对象输入，再在应用的非实时线程构造 ost::Scene。每个登录会话限一个生产者。应用和发送端使用同一 Windows 用户。

在单个音频线程上，每周期调用 scene.submit(renderQpc, frames, voices)。renderQpc 为渲染开始时的 QueryPerformanceCounter 计数。voices 是 ost::Voice 数组，每个对象使用唯一稳定的 ID、XYZ 坐标、增益及 48 kHz 单声道 Float32 样本。每周期最多 56 个动态对象，另预留 8 个 PCM 声道。首次提交设 created，最后一次设 ended。提交返回 false 时检查参数或队列占用，不阻塞音频线程。结束后调用 scene.finish()，返回 false 时在控制线程重试或检查连接。

本机测试先关闭原生发送端，在 Visual Studio x64 开发者命令提示符中执行 test.cmd。scene_test.cpp 使用本机测试共享内存，不发送网络数据。测试程序只做数据校验。
