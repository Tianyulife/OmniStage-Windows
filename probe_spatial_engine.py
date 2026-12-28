"""Short, count-only audiodg probe using symbols from the exact local image.

No audio is copied in this first stage. Frida patches are removed on detach.
"""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import struct
import sys
import time

ROOT = Path(__file__).parent
sys.path.insert(0, str(ROOT / '.deps'))
import frida

# Both exact images were checked against their public symbols. The hooked
# function bodies (including MainPluginRenderer::Process) are byte-identical.
SUPPORTED_SHA256 = {
    '0d0d3f8a235f777cc8c4cd544c03db9cbeb3086ea93b6874971275f511597500': '10.0.26100.9974',
    '8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc': '10.0.26100.10248',
}


def debug_privilege():
    from ctypes import wintypes as w
    class Luid(ctypes.Structure):
        _fields_ = [('low', w.DWORD), ('high', w.LONG)]
    class Privileges(ctypes.Structure):
        _fields_ = [('count', w.DWORD), ('luid', Luid), ('attributes', w.DWORD)]
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    advapi = ctypes.WinDLL('advapi32', use_last_error=True)
    kernel.GetCurrentProcess.restype = w.HANDLE
    kernel.CloseHandle.argtypes = [w.HANDLE]
    advapi.OpenProcessToken.argtypes = [w.HANDLE, w.DWORD, ctypes.POINTER(w.HANDLE)]
    advapi.LookupPrivilegeValueW.argtypes = [w.LPCWSTR, w.LPCWSTR, ctypes.POINTER(Luid)]
    advapi.AdjustTokenPrivileges.argtypes = [w.HANDLE, w.BOOL, ctypes.POINTER(Privileges),
                                           w.DWORD, ctypes.c_void_p, ctypes.c_void_p]
    token = w.HANDLE()
    if not advapi.OpenProcessToken(kernel.GetCurrentProcess(), 0x28, ctypes.byref(token)):
        return {'enabled': False, 'error': ctypes.get_last_error()}
    try:
        privileges = Privileges()
        privileges.count = 1
        privileges.attributes = 2
        if not advapi.LookupPrivilegeValueW(None, 'SeDebugPrivilege', ctypes.byref(privileges.luid)):
            return {'enabled': False, 'error': ctypes.get_last_error()}
        ctypes.set_last_error(0)
        ok = advapi.AdjustTokenPrivileges(token, False, ctypes.byref(privileges), 0, None, None)
        error = ctypes.get_last_error()
        return {'enabled': bool(ok) and error == 0, 'error': error}
    finally:
        kernel.CloseHandle(token)


def targets():
    image = Path(r'C:\Windows\System32\audioeng.dll').read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest not in SUPPORTED_SHA256:
        raise RuntimeError('audioeng.dll changed; unsupported SHA256=' + digest +
                           '; resolve and inspect its symbols again')
    pe = struct.unpack_from('<I', image, 0x3c)[0]
    count = struct.unpack_from('<H', image, pe + 6)[0]
    table = pe + 24 + struct.unpack_from('<H', image, pe + 20)[0]
    sections = []
    for index in range(count):
        size, rva, raw_size, raw = struct.unpack_from('<IIII', image, table + index * 40 + 8)
        sections.append((rva, min(size, raw_size), raw))
    symbols = json.loads((ROOT / 'audioeng_symbols.json').read_text(encoding='utf-8'))
    selected = []
    for symbol in symbols:
        name = symbol['name']
        wanted = (name.startswith('?Process@MainPluginRenderer@') or
                  (name.startswith(('?SetAudioObject@', '?SetAudioObjectWithMetadataReader@',
                                    '?Process@', '?Reset@', '??_G')) and
                   'AsarEncoderWrapper@' in name))
        if not wanted:
            continue
        address = int(symbol['rva'], 16)
        for rva, size, raw in sections:
            if rva <= address < rva + size:
                offset = raw + address - rva
                selected.append({**symbol, 'bytes': list(image[offset:offset + 16])})
                break
    if not selected:
        raise RuntimeError('No matching public symbols')
    return digest, selected


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--pid', type=int, required=True)
    parser.add_argument('--seconds', type=int, default=10, choices=range(1, 31))
    parser.add_argument('--capture', action='store_true')
    parser.add_argument('--objects', action='store_true',
                        help='Copy up to 128 successful object submissions for format inspection')
    args = parser.parse_args()
    result = {'pid': args.pid, 'stage': 'object-inspection' if args.objects else 'count-only',
              'events': [], 'attached': False, 'object_blocks': 0, 'pcm_bytes': 0}
    session = None
    script = None
    try:
        digest, selected = targets()
        result.update(audioeng_sha256=digest, targets=selected,
                      elevated=bool(ctypes.windll.shell32.IsUserAnAdmin()))
        if not args.capture:
            result['status'] = 'offline_preflight_complete'
            return
        result['debug_privilege'] = debug_privilege()
        import subprocess
        verified = subprocess.run(
            ['powershell.exe', '-NoProfile', '-Command',
             f'(Get-Process -Id {args.pid} -ErrorAction Stop).ProcessName'],
            capture_output=True, text=True, timeout=10, check=True).stdout.strip()
        if verified.lower() != 'audiodg':
            raise RuntimeError('Target PID is not audiodg.exe')
        session = frida.attach(args.pid)
        result['attached'] = True
        code = ('const copyObjects=' + json.dumps(args.objects) + ';const targets=' +
                json.dumps(selected) + ';' + r'''
const module = Process.getModuleByName('audioeng.dll');
const counts = {};
const unique = new Set();
let copied = 0;
const qpc= new NativeFunction(Process.getModuleByName('kernel32.dll')
    .getExportByName('QueryPerformanceCounter'),'int',['pointer']);
const qpf= new NativeFunction(Process.getModuleByName('kernel32.dll')
    .getExportByName('QueryPerformanceFrequency'),'int',['pointer']);
const clock=Memory.alloc(8);
qpf(clock);
const frequency=clock.readS64().toString();
for (const target of targets) {
    const address = module.base.add(parseInt(target.rva,16));
    const actual = new Uint8Array(address.readByteArray(16));
    if (!target.bytes.every((b,i)=>actual[i]===b)) throw new Error('Entry mismatch: '+target.name);
}
for (const target of targets) {
    if(unique.has(target.rva))continue;
    unique.add(target.rva);
    counts[target.rva]={name:target.name,calls:0};
    Interceptor.attach(module.base.add(parseInt(target.rva,16)),{
        onEnter(args){
            counts[target.rva].calls++;
            this.record=null;
            if(!copyObjects || copied>=128 || !target.name.startsWith('?SetAudioObject@'))return;
            try {
                const frames=args[4].toUInt32();
                if(frames===0 || frames>2048)return;
                const properties=args[2];
                const gain=this.context.rsp.add(0x30).readFloat();
                const fields=[properties.add(16).readFloat(),properties.add(20).readFloat(),
                    properties.add(24).readFloat(),properties.add(28).readFloat(),gain];
                if(!fields.every(Number.isFinite))return;
                qpc(clock);
                this.record={kind:'object',rva:target.rva,encoder:args[0].toString(),
                    qpc:clock.readS64().toString(),qpc_frequency:frequency,
                    frames:frames,id:properties.readU32(),type:properties.add(8).readU32(),
                    property_flags:properties.add(12).readU32(),
                    xyz:fields.slice(0,3),property_gain:fields[3],call_gain:gain,
                    pcm_null:args[3].isNull(),layout_status:'upstream-layout-awaiting-live-validation',
                    properties_raw:Array.from(new Uint8Array(properties.readByteArray(32)))};
                this.pcm=args[3].isNull() ? new Uint8Array(frames*4).buffer : args[3].readByteArray(frames*4);
            } catch(error) { send({kind:'inspection_error',error:String(error)}); }
        },
        onLeave(hr){
            if(this.record && hr.toInt32()>=0 && copied<128){
                copied++;
                send(this.record,this.pcm);
            }
        }
    });
}
Interceptor.flush();
rpc.exports={snapshot(){return counts;}};
send({kind:'ready',stage:copyObjects?'object-inspection':'count-only',hooks:unique.size});
''')

        def message(event, data):
            result['events'].append(event)
            if data is not None and event.get('payload', {}).get('kind') == 'object':
                block = ROOT / f"spatial_object_{result['object_blocks']:03d}.f32"
                block.write_bytes(data)
                event['payload']['pcm_file'] = block.name
                event['payload']['pcm_sha256'] = hashlib.sha256(data).hexdigest()
                result['object_blocks'] += 1
                result['pcm_bytes'] += len(data)

        script = session.create_script(code)
        script.on('message', message)
        script.load()
        time.sleep(args.seconds)
        result['counts'] = script.exports_sync.snapshot()
        result['status'] = 'completed'
    except Exception as error:
        result['status'] = 'failed'
        result['error'] = str(error)
    finally:
        if session is not None:
            try:
                session.detach()
                result['detached'] = True
            except Exception as error:
                result['detach_error'] = str(error)
        path = ROOT / ('spatial_probe_live.json' if args.capture else 'spatial_probe_preflight.json')
        path.write_text(json.dumps(result, indent=2), encoding='utf-8')
        print(json.dumps({k:v for k,v in result.items() if k != 'targets'}, indent=2), flush=True)


if __name__ == '__main__':
    main()
