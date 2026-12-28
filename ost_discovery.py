"""LAN-only mDNS advertisement and bounded UDP request/reply discovery."""
import json
import socket
import threading
import time
import sys
import subprocess

from ost_pairing import lan_address
from ost_protocol import PROTOCOL

UDP_PORT = 47185
SERVICE = '_omnistage._tcp.local.'


def local_addresses():
    # Enumerate adapters locally; do not resolve the computer name through DNS.
    import ifaddr
    return sorted({ip.ip for adapter in ifaddr.get_adapters() for ip in adapter.ips
                   if isinstance(ip.ip, str) and lan_address(ip.ip) and not ip.ip.startswith('127.')})


def network_interfaces():
    """Classify adapters locally, without inferring Thunderbolt from an IP range."""
    if sys.platform == 'win32':
        command = ("$OutputEncoding=[Console]::OutputEncoding=[Text.UTF8Encoding]::new(); "
            "@(Get-NetAdapter | Where-Object Status -eq 'Up' | ForEach-Object { "
            "$a=$_; Get-NetIPAddress -InterfaceIndex $a.ifIndex -AddressFamily IPv4 "
            "-ErrorAction SilentlyContinue | ForEach-Object { "
            "[pscustomobject]@{address=$_.IPAddress;name=$a.Name;description=$a.InterfaceDescription} "
            "} }) | ConvertTo-Json -Compress")
        try:
            result = subprocess.run(['powershell.exe', '-NoProfile', '-Command', command],
                capture_output=True, encoding='utf-8', timeout=10, check=True,
                creationflags=subprocess.CREATE_NO_WINDOW)
            items = json.loads(result.stdout or '[]')
            if isinstance(items, dict):
                items = [items]
            interfaces = []
            for item in items:
                address = item['address']
                if not lan_address(address) or address.startswith('127.'):
                    continue
                description = item['description'] or ''
                thunderbolt = 'thunderbolt' in description.lower() or '雷电' in description
                interfaces.append(dict(address=address, name=item['name'],
                    description=description, thunderbolt=thunderbolt))
            return sorted(interfaces, key=lambda x: (not x['thunderbolt'], x['address']))
        except (OSError, ValueError, KeyError, subprocess.SubprocessError):
            pass
    return [dict(address=ip, name='', description='', thunderbolt=False) for ip in local_addresses()]


def transport_for_address(address, interfaces):
    item = next((item for item in interfaces if item['address'] == address), None)
    return 'thunderbolt' if item and item['thunderbolt'] else 'lan'


class Discovery:
    def __init__(self, identity, port, bind='0.0.0.0', transport='auto'):
        self.stop = threading.Event()
        self.udp = self.zc = self.info = None
        self.thread = None
        self.errors = []
        self.description = {'protocol': PROTOCOL, 'device_id': identity['device_id'],
                            'name': socket.gethostname(), 'tcp_port': port,
                            'pairing': 'none', 'transport': transport,
                            'codec': 'raw' if transport == 'thunderbolt' else 'auto'}
        try:
            self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.udp.bind((bind, UDP_PORT))
            self.udp.settimeout(0.25)
            self.thread = threading.Thread(target=self.serve, daemon=True)
            self.thread.start()
        except OSError as error:
            self.errors.append('UDP: ' + str(error))
            if self.udp:
                self.udp.close()
                self.udp = None
        try:
            from zeroconf import Zeroconf, ServiceInfo, IPVersion
            addresses = [bind] if bind != '0.0.0.0' else local_addresses()
            if not addresses:
                raise ValueError('No LAN IPv4 interface')
            self.zc = Zeroconf(interfaces=addresses, ip_version=IPVersion.V4Only)
            self.info = ServiceInfo(SERVICE, 'OST-' + identity['device_id'][:12] + '.' + SERVICE,
                port=port, addresses=[socket.inet_aton(ip) for ip in addresses],
                properties={key: str(value) for key, value in self.description.items()},
                server='ost-' + identity['device_id'] + '.local.')
            self.zc.register_service(self.info, allow_name_change=True)
        except Exception as error:
            self.errors.append('mDNS: ' + str(error))

    def serve(self):
        # A global rate limit prevents discovery response floods without retaining peer state.
        next_reply = 0
        while not self.stop.is_set():
            try:
                data, peer = self.udp.recvfrom(1025)
                if len(data) > 1024 or not lan_address(peer[0]) or time.monotonic() < next_reply:
                    continue
                query = json.loads(data)
                if query.get('query') != 'OST_DISCOVER/1':
                    continue
                nonce = query.get('nonce')
                if not isinstance(nonce, str) or len(nonce) > 64:
                    continue
                reply = dict(self.description, nonce=nonce)
                self.udp.sendto(json.dumps(reply, separators=(',', ':')).encode(), peer)
                next_reply = time.monotonic() + 0.1
            except socket.timeout:
                continue
            except (ValueError, AttributeError, UnicodeError):
                continue
            except OSError:
                break

    def close(self):
        self.stop.set()
        if self.thread:
            self.thread.join(1)
        if self.udp:
            self.udp.close()
        if self.zc:
            try:
                if self.info:
                    self.zc.unregister_service(self.info)
            except Exception:
                pass
            finally:
                self.zc.close()
