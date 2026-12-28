# Mac 接入：雷电 Raw Ethernet / OST-L2/1

本版放弃TCP音频传输，不能连接旧IP:47186。只通过雷电网卡交换 EtherType **0x88B5** 帧，无IP、UDP、TCP报头，不需要配对密钥。

## 先验证原始链路

下载仓库源码，在项目根目录执行：

```sh
sudo python3 l2_receiver.py --list
sudo python3 l2_receiver.py --interface <列表中的雷电接口> --report ost-l2-mac.json
```

Windows先运行 OST-Compat.exe，Mac启动接收后，在Windows核对接收端MAC并确认发送。接口可能是enX或Thunderbolt bridge；使用列表输出，不猜接口名。macOS侧拒绝普通网卡及包含非雷电成员的bridge。

该Python程序不播放声音，仅收包、重组和校验。系统libpcap由BPF提供收发，不需要pip依赖。若系统没有Python3需先准备解释器；开发与安装可联网，运行链路不依赖互联网。

## 接入现有 Spatial Renderer

保留原libpcap/BPF框架和renderer，替换原TCP读流/握手代码：

1. 过滤 `ether proto 0x88b5`，使用原始Ethernet II帧；不要再构造或解析IP/UDP。
2. 处理OST-L2头、DISCOVER/OFFER/START、session和MAC绑定，见 l2_protocol.py / l2_transport.py。发现直接二层广播，音频单播；无IP/端口配置。
3. 以session+sequence重组独立消息。MTU1500，56字节自定义头，分片payload1444字节；检查CRC/片号/偏移。50ms缺片丢弃，不等待前一条记录，内存上限8MiB/16条。
4. 完整DATA消息即一条OST/2记录。用 l2_receiver.decode_record() 解出kind、metadata、PCM。这里沿用OST/2的记录格式，是为了保留空间对象接口，并不是TCP连接。
5. Float32 LE PCM始终raw，不压缩；没有HMAC尾部。把原有metadata和PCM送入现有空间渲染队列，坐标/增益/对象生命周期保持原实现。
6. 按start_frame补缺口，过期周期丢弃或有界concealment，不能重复上一块。若生命周期事件丢失，以当前QUANTUM完整对象状态恢复，避免永久等待已丢失事件。
7. 独立网络线程持续读取、重组、校验；渲染线程不可阻塞BPF读取。接收队列最多64条/8MiB，溢出丢最旧。播放时钟漂移补偿继续保留。
8. 每250ms PING/PONG，回显echo_ns；3秒无有效回应认为链路失活。该机制只测RTT与保活，不确认音频、不触发音频重传。

发送端只允许雷电网卡。双端检查MAC/session用于会话过滤，不提供密码认证或加密。完整收到的PCM位级一致，但无重传协议不能保证所有周期都送达。

## 测试框架

Windows（先关闭发送端GUI）：

```powershell
python -B l2_probe.py --server --duration 60 --objects 32 --report ost-l2-windows.json
```

Mac运行上面的l2_receiver。Windows使用Npcap Packet API和QueryPerformanceCounter计时；macOS继续libpcap/BPF与本端单调时钟。双方时钟原点不同，只能用本端PING回显计算RTT，不能直接相减当单向延迟。

比较Mac报告的END `hash_match`、完整周期数、sequence缺口、CRC/重组超时和RTT。注入成功不代表收到；本机自捕获也不代表跨雷电链路成功。

## 当前验证边界

Windows本机已验证Npcap真实网卡注入并自捕获0x88B5帧。34项本地测试通过，包含全程禁止IP socket的L2发现/音频流及捕获模拟。本次尚未在Mac实际运行，不能视为双端链路、macOS API或Spatial Renderer已验收。

完整逐字节规范与空间元数据见 OST_PROTOCOL.md。
