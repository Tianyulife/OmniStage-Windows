"""Npcap Packet API on Windows; unchanged libpcap/BPF architecture on macOS."""
import ctypes as c
from ctypes import wintypes as w
import os
from pathlib import Path
import select
import sys
import threading
import time
from collections import deque

from l2_interfaces import select_interface
from l2_protocol import mac_bytes, mac_text


class BpfInsn(c.Structure):
    _fields_ = [('code', c.c_ushort), ('jt', c.c_ubyte), ('jf', c.c_ubyte), ('k', c.c_uint32)]


class BpfProgram(c.Structure):
    _fields_ = [('length', c.c_uint), ('instructions', c.POINTER(BpfInsn))]


class Overlapped(c.Structure):
    _fields_ = [('internal', c.c_size_t), ('internal_high', c.c_size_t),
                ('offset', w.DWORD), ('offset_high', w.DWORD), ('event', w.HANDLE)]


class Packet(c.Structure):
    _fields_ = [('event', w.HANDLE), ('overlapped', Overlapped), ('buffer', c.c_void_p),
                ('length', w.UINT), ('received', w.DWORD), ('complete', c.c_ubyte)]


class Pcap:
    def __init__(self, device, include_outbound=False):
        self.interface = select_interface(device)
        self.device = self.interface['device']
        self.include_outbound = include_outbound
        self.send_lock = threading.Lock()
        self.closed = False
        self.tx = self.rx = None
        self.pending = deque()
        self.packet = None
        self.tx_packet = None
        try:
            if sys.platform == 'win32':
                self._windows()
            else:
                self._mac()
        except Exception:
            self.close()
            raise

    def _windows(self):
        # Load only the installed system Npcap runtime; do not bundle its DLL/driver.
        candidates = [Path(os.environ['WINDIR']) / 'System32' / 'Npcap' / 'Packet.dll',
                      Path(os.environ['WINDIR']) / 'System32' / 'Packet.dll']
        path = next((p for p in candidates if p.exists()), None)
        if path is None:
            raise OSError('Npcap Packet.dll is missing; install Npcap first')
        self.dll = c.WinDLL(str(path), use_last_error=True)
        signatures = {
            'PacketOpenAdapter': ([c.c_char_p], c.c_void_p),
            'PacketCloseAdapter': ([c.c_void_p], None),
            'PacketAllocatePacket': ([], c.POINTER(Packet)),
            'PacketFreePacket': ([c.POINTER(Packet)], None),
            'PacketInitPacket': ([c.POINTER(Packet), c.c_void_p, w.UINT], None),
            'PacketSetBuff': ([c.c_void_p, c.c_int], c.c_ubyte),
            'PacketSetReadTimeout': ([c.c_void_p, c.c_int], c.c_ubyte),
            'PacketSetMinToCopy': ([c.c_void_p, c.c_int], c.c_ubyte),
            'PacketSetBpf': ([c.c_void_p, c.POINTER(BpfProgram)], c.c_ubyte),
            'PacketGetReadEvent': ([c.c_void_p], w.HANDLE),
            'PacketReceivePacket': ([c.c_void_p, c.POINTER(Packet), c.c_ubyte], c.c_ubyte),
            'PacketSendPacket': ([c.c_void_p, c.POINTER(Packet), c.c_ubyte], c.c_ubyte),
        }
        for name, (args, ret) in signatures.items():
            f = getattr(self.dll, name)
            f.argtypes, f.restype = args, ret
        self.rx = self.dll.PacketOpenAdapter(self.device.encode('ascii'))
        if not self.rx:
            raise OSError(c.get_last_error(), 'Npcap cannot open Thunderbolt adapter; administrator access required')
        self.tx = self.dll.PacketOpenAdapter(self.device.encode('ascii'))
        if not self.tx:
            raise OSError(c.get_last_error(), 'Npcap cannot open transmit adapter')
        # BPF: load EtherType at byte12; accept only 0x88B5.
        if self.include_outbound:
            insns = (BpfInsn * 4)(BpfInsn(0x28, 0, 0, 12), BpfInsn(0x15, 0, 1, 0x88B5),
                                  BpfInsn(0x06, 0, 0, 65535), BpfInsn(0x06, 0, 0, 0))
        else:
            # Reject our own injected frames inside the kernel, before user-space
            # capture can compete with game audio at thousands of packets/second.
            mac = mac_bytes(self.interface['mac'])
            insns = (BpfInsn * 8)(BpfInsn(0x28, 0, 0, 12), BpfInsn(0x15, 0, 5, 0x88B5),
                BpfInsn(0x20, 0, 0, 6), BpfInsn(0x15, 0, 2, int.from_bytes(mac[:4], 'big')),
                BpfInsn(0x28, 0, 0, 10), BpfInsn(0x15, 1, 0, int.from_bytes(mac[4:], 'big')),
                BpfInsn(0x06, 0, 0, 65535), BpfInsn(0x06, 0, 0, 0))
        program = BpfProgram(len(insns), insns)
        for function, value in ((self.dll.PacketSetBuff, 4 * 1024 * 1024),
                                (self.dll.PacketSetReadTimeout, -1),
                                (self.dll.PacketSetMinToCopy, 0)):
            if not function(self.rx, value):
                raise OSError(c.get_last_error(), 'Npcap immediate receive configuration failed')
        if not self.dll.PacketSetBpf(self.rx, c.byref(program)):
            raise OSError(c.get_last_error(), 'Npcap EtherType filter failed')
        drop = (BpfInsn * 1)(BpfInsn(0x06, 0, 0, 0))
        if not self.dll.PacketSetBpf(self.tx, c.byref(BpfProgram(1, drop))):
            raise OSError(c.get_last_error(), 'Npcap transmit-only filter failed')
        self.event = self.dll.PacketGetReadEvent(self.rx)
        if not self.event:
            raise OSError('Npcap receive event unavailable')
        self.kernel = c.WinDLL('kernel32', use_last_error=True)
        self.kernel.WaitForSingleObject.argtypes = [w.HANDLE, w.DWORD]
        self.kernel.WaitForSingleObject.restype = w.DWORD
        self.buffer = c.create_string_buffer(1024 * 1024)
        self.packet = self.dll.PacketAllocatePacket()
        if not self.packet:
            raise MemoryError('Npcap packet allocation failed')
        self.dll.PacketInitPacket(self.packet, self.buffer, len(self.buffer))
        self.tx_packet = self.dll.PacketAllocatePacket()
        if not self.tx_packet:
            raise MemoryError('Npcap transmit packet allocation failed')
        self.backend = 'Npcap Packet API / MinToCopy=0 / QPC'

    def _mac(self):
        self.dll = c.CDLL('/usr/lib/libpcap.A.dylib')
        for name, args, restype in [
            ('pcap_create', [c.c_char_p, c.c_char_p], c.c_void_p),
            ('pcap_set_snaplen', [c.c_void_p, c.c_int], c.c_int),
            ('pcap_set_timeout', [c.c_void_p, c.c_int], c.c_int),
            ('pcap_set_immediate_mode', [c.c_void_p, c.c_int], c.c_int),
            ('pcap_set_buffer_size', [c.c_void_p, c.c_int], c.c_int),
            ('pcap_activate', [c.c_void_p], c.c_int),
            ('pcap_datalink', [c.c_void_p], c.c_int),
            ('pcap_setnonblock', [c.c_void_p, c.c_int, c.c_char_p], c.c_int),
            ('pcap_compile', [c.c_void_p, c.POINTER(BpfProgram), c.c_char_p, c.c_int, c.c_uint32], c.c_int),
            ('pcap_setfilter', [c.c_void_p, c.POINTER(BpfProgram)], c.c_int),
            ('pcap_freecode', [c.POINTER(BpfProgram)], None),
            ('pcap_geterr', [c.c_void_p], c.c_char_p),
            ('pcap_get_selectable_fd', [c.c_void_p], c.c_int),
            ('pcap_sendpacket', [c.c_void_p, c.c_void_p, c.c_int], c.c_int),
            ('pcap_close', [c.c_void_p], None)]:
            f = getattr(self.dll, name); f.argtypes, f.restype = args, restype
        class Timeval(c.Structure):
            _fields_ = [('seconds', c.c_long), ('microseconds', c.c_int32)]
        class Header(c.Structure):
            _fields_ = [('timestamp', Timeval), ('caplen', c.c_uint32), ('length', c.c_uint32)]
        self.pcap_header = Header
        self.dll.pcap_next_ex.argtypes = [c.c_void_p, c.POINTER(c.POINTER(Header)), c.POINTER(c.c_void_p)]
        self.dll.pcap_next_ex.restype = c.c_int
        error = c.create_string_buffer(256)
        for role in ('rx', 'tx'):
            handle = self.dll.pcap_create(self.device.encode(), error)
            if not handle:
                raise OSError(error.value.decode(errors='replace'))
            setattr(self, role, handle)
            for name, value in [('pcap_set_snaplen', 65535), ('pcap_set_timeout', 1),
                                ('pcap_set_buffer_size', 4 * 1024 * 1024), ('pcap_set_immediate_mode', 1)]:
                if getattr(self.dll, name)(handle, value) != 0:
                    raise OSError('libpcap configuration failed: ' + name)
            if self.dll.pcap_activate(handle) < 0 or self.dll.pcap_datalink(handle) != 1:
                raise OSError('BPF requires Ethernet DLT_EN10MB and sudo access')
        program = BpfProgram()
        expression = 'ether proto 0x88b5'
        if not self.include_outbound:
            expression += ' and not ether src ' + mac_text(mac_bytes(self.interface['mac']))
        if self.dll.pcap_compile(self.rx, c.byref(program), expression.encode('ascii'), 1, 0xffffffff):
            raise OSError('BPF filter compilation failed')
        try:
            if self.dll.pcap_setfilter(self.rx, c.byref(program)):
                raise OSError('BPF filter installation failed')
        finally:
            self.dll.pcap_freecode(c.byref(program))
        drop = (BpfInsn * 1)(BpfInsn(0x06, 0, 0, 0))
        if self.dll.pcap_setfilter(self.tx, c.byref(BpfProgram(1, drop))):
            raise OSError('BPF transmit-only filter failed')
        if self.dll.pcap_setnonblock(self.rx, 1, error):
            raise OSError(error.value.decode(errors='replace'))
        self.fd = self.dll.pcap_get_selectable_fd(self.rx)
        self.backend = 'libpcap / BPF / immediate'

    def send(self, frame):
        with self.send_lock:
            if self.closed:
                raise OSError('L2 adapter is closed')
            data = c.create_string_buffer(frame)
            if sys.platform == 'win32':
                self.dll.PacketInitPacket(self.tx_packet, data, len(frame))
                if not self.dll.PacketSendPacket(self.tx, self.tx_packet, 1):
                    raise OSError(c.get_last_error(), 'Npcap frame injection failed')
            elif self.dll.pcap_sendpacket(self.tx, data, len(frame)):
                raise OSError(self.dll.pcap_geterr(self.tx).decode(errors='replace'))

    def receive(self, timeout=0.02):
        if self.pending:
            return self.pending.popleft()
        if sys.platform == 'win32':
            result = self.kernel.WaitForSingleObject(self.event, max(0, int(timeout * 1000)))
            if result == 258:
                return None
            if result != 0:
                raise OSError(c.get_last_error(), 'Npcap event wait failed')
            if not self.dll.PacketReceivePacket(self.rx, self.packet, 1):
                raise OSError(c.get_last_error(), 'Npcap receive failed')
            import struct
            received = self.packet.contents.received
            if received > len(self.buffer):
                raise ValueError('Npcap receive buffer length exceeded')
            data = c.string_at(self.buffer, received)
            offset = 0
            while offset + 18 <= len(data):
                _, _, caplen, _, hdrlen = struct.unpack_from('<IIIIH', data, offset)
                if hdrlen < 18 or caplen > 65535 or offset + hdrlen + caplen > len(data):
                    raise ValueError('Invalid Npcap BPF capture header')
                self.pending.append(data[offset + hdrlen:offset + hdrlen + caplen])
                offset += (hdrlen + caplen + 3) & ~3
            return self.pending.popleft() if self.pending else None
        header, data = c.POINTER(self.pcap_header)(), c.c_void_p()
        result = self.dll.pcap_next_ex(self.rx, c.byref(header), c.byref(data))
        if result == 1:
            if header.contents.caplen > 65535:
                raise ValueError('Oversized BPF capture')
            return c.string_at(data, header.contents.caplen)
        if result < 0:
            raise OSError('BPF capture failed')
        if self.fd >= 0:
            select.select([self.fd], [], [], timeout)
        else:
            time.sleep(min(timeout, 0.0005))
        return None

    def close(self):
        if not hasattr(self, 'dll'):
            return
        if not self.send_lock.acquire(timeout=1):
            raise TimeoutError('Npcap injection is still active; adapter was not freed underneath it')
        try:
            self.closed = True
            if self.packet:
                self.dll.PacketFreePacket(self.packet)
                self.packet = None
            if self.tx_packet:
                self.dll.PacketFreePacket(self.tx_packet)
                self.tx_packet = None
            for role in ('rx', 'tx'):
                handle = getattr(self, role, None)
                if handle:
                    if sys.platform == 'win32':
                        self.dll.PacketCloseAdapter(handle)
                    else:
                        self.dll.pcap_close(handle)
                    setattr(self, role, None)
        finally:
            self.send_lock.release()
