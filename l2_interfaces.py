"""Thunderbolt-only interface inventory. No IP routes or IP addresses are used."""
import json
import re
import subprocess
import sys


def interfaces():
    if sys.platform == 'win32':
        command = ("$OutputEncoding=[Console]::OutputEncoding=[Text.UTF8Encoding]::new(); "
            "@(Get-NetAdapter | Where-Object { $_.Status -eq 'Up' -and "
            "($_.InterfaceDescription -match 'Thunderbolt|雷电') } | ForEach-Object { "
            "[pscustomobject]@{name=$_.Name;description=$_.InterfaceDescription;"
            "guid=$_.InterfaceGuid.ToString();mac=$_.MacAddress} }) | ConvertTo-Json -Compress")
        result = subprocess.run(['powershell.exe', '-NoProfile', '-Command', command],
            capture_output=True, encoding='utf-8', check=True, timeout=10,
            creationflags=subprocess.CREATE_NO_WINDOW)
        data = json.loads(result.stdout or '[]')
        if isinstance(data, dict):
            data = [data]
        return [dict(name=x['name'], description=x['description'],
                     device='\\Device\\NPF_{' + x['guid'].strip('{}') + '}', mac=x['mac']) for x in data if x['mac']]
    if sys.platform != 'darwin':
        raise OSError('OST-L2 supports Windows Npcap and macOS BPF only')
    ports = subprocess.run(['networksetup', '-listallhardwareports'], capture_output=True,
                           text=True, check=True, timeout=5).stdout
    allowed = set()
    for block in ports.split('\n\n'):
        if 'Thunderbolt' in block:
            match = re.search(r'Device: (\S+)', block)
            if match and match[1].startswith('en'):
                allowed.add(match[1])
    all_names = subprocess.run(['ifconfig', '-l'], capture_output=True, text=True, check=True, timeout=5).stdout.split()
    records = {}
    for name in all_names:
        records[name] = subprocess.run(['ifconfig', name], capture_output=True, text=True, check=True, timeout=5).stdout
    for name, info in records.items():
        members = re.findall(r'\bmember: (\S+)', info)
        if members and set(members) <= allowed:
            allowed.add(name)
    result = []
    for name in sorted(allowed):
        info = records.get(name, '')
        mac = re.search(r'\bether ([0-9a-f:]{17})', info)
        if mac and 'status: active' in info:
            result.append(dict(name=name, description='Thunderbolt/BPF', device=name, mac=mac[1]))
    return result


def select_interface(device):
    candidates = interfaces()
    match = next((x for x in candidates if device in (x['device'], x['name'])), None)
    if match is None:
        raise ValueError('Only an active Thunderbolt networking interface may be opened')
    return match
