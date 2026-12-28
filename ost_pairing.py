"""Local device identity and LAN address policy; no pairing or shared secret."""
import ipaddress
import json
import secrets


def lan_address(address):
    ip = ipaddress.ip_address(address)
    return ip.version == 4 and (ip.is_loopback or ip.is_link_local or
        any(ip in network for network in (ipaddress.ip_network('10.0.0.0/8'),
            ipaddress.ip_network('172.16.0.0/12'), ipaddress.ip_network('192.168.0.0/16'))))


def load_identity(path):
    if path.exists():
        identity = json.loads(path.read_text(encoding='utf-8'))
        device_id = identity['device_id']
        if len(device_id) != 32 or len(bytes.fromhex(device_id)) != 16:
            raise ValueError('Invalid local device ID')
        # Older files may contain a secret. It is neither loaded nor transmitted.
        return {'device_id': device_id}
    identity = {'device_id': secrets.token_hex(16)}
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('x', encoding='utf-8') as output:
        json.dump(identity, output)
    return identity
