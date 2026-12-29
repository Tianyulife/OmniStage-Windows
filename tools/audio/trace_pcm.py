"""Bounded, read-only PCM path diagnostic for this verified audioeng build.

Run from an elevated terminal. Dependencies can live in --deps (no global install).
Only counts, addresses and signal statistics are saved; no audio samples are saved.
"""
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import traceback

ROOT = Path(__file__).resolve().parents[2]
SUPPORTED = '8c5d9f97de8554526293bb8f816ca01cff0ee3734313acd0e6cc0af15b48dafc'
TARGETS = {
    '?APOProcess@CAudioMixer@@': 'mixer',
    '?APOProcess@CAudioVolume@@': 'volume',
    '?APOProcess@CAudioLimiter@@': 'limiter',
    '?APOProcess@CAudioCopy@@': 'copy',
    '?APOProcess@CAudioMeter@@': 'meter',
    '?APOProcess@CAdaptiveSpatialAudioRenderer@@': 'spatial_renderer',
}


def enable_debug_privilege():
    from ctypes import wintypes as w
    class Luid(ctypes.Structure):
        _fields_ = [('low', w.DWORD), ('high', w.LONG)]
    class Privileges(ctypes.Structure):
        _fields_ = [('count', w.DWORD), ('luid', Luid), ('attributes', w.DWORD)]
    adv = ctypes.WinDLL('advapi32', use_last_error=True)
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.GetCurrentProcess.restype = w.HANDLE
    adv.OpenProcessToken.argtypes = [w.HANDLE, w.DWORD, ctypes.POINTER(w.HANDLE)]
    adv.LookupPrivilegeValueW.argtypes = [w.LPCWSTR, w.LPCWSTR, ctypes.POINTER(Luid)]
    adv.AdjustTokenPrivileges.argtypes = [w.HANDLE, w.BOOL, ctypes.POINTER(Privileges), w.DWORD, ctypes.c_void_p, ctypes.c_void_p]
    kernel.CloseHandle.argtypes = [w.HANDLE]
    token = w.HANDLE()
    if not adv.OpenProcessToken(kernel.GetCurrentProcess(), 0x28, ctypes.byref(token)):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        p = Privileges(); p.count = 1; p.attributes = 2
        if not adv.LookupPrivilegeValueW(None, 'SeDebugPrivilege', ctypes.byref(p.luid)):
            raise ctypes.WinError(ctypes.get_last_error())
        ctypes.set_last_error(0)
        if not adv.AdjustTokenPrivileges(token, False, ctypes.byref(p), 0, None, None) or ctypes.get_last_error():
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel.CloseHandle(token)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deps', type=Path, default=Path(os.environ['TEMP']) / 'ost-audio-inspect')
    parser.add_argument('--output', type=Path, default=ROOT / 'diagnostics' / 'pcm-trace' / 'trace.json')
    parser.add_argument('--seconds', type=int, default=6)
    parser.add_argument('--no-beep', action='store_true')
    parser.add_argument('--compare-loopback', action='store_true')
    parser.add_argument('--targets', help='Comma-separated short names (default: all candidates)')
    parser.add_argument('--input-only', action='store_true', help='Fingerprint inputs only')
    args = parser.parse_args()
    if not 2 <= args.seconds <= 15:
        parser.error('--seconds must be 2..15')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    report = {'time': time.strftime('%Y-%m-%dT%H:%M:%S%z'), 'status': 'starting'}
    def save():
        args.output.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf-8')
    save()
    session = script = reference = None
    try:
        if not ctypes.windll.shell32.IsUserAnAdmin():
            raise PermissionError('An elevated terminal is required to inspect audiodg.exe')
        enable_debug_privilege()
        sys.path.insert(0, str(args.deps))
        import frida
        import pefile
        from pycaw.pycaw import AudioUtilities
        image = Path(os.environ['WINDIR']) / 'System32' / 'audioeng.dll'
        data = image.read_bytes()
        report['image_sha256'] = hashlib.sha256(data).hexdigest()
        if report['image_sha256'] != SUPPORTED:
            raise RuntimeError('Unsupported audioeng.dll: offsets must be re-verified')
        pe = pefile.PE(data=data)
        symbols = json.loads((ROOT / 'audioeng_symbols.json').read_text())
        targets = []
        for prefix, short in TARGETS.items():
            if args.targets and short not in args.targets.split(','):
                continue
            matches = [s for s in symbols if s['name'].startswith(prefix)]
            if len(matches) != 1:
                raise RuntimeError('Ambiguous symbol: ' + prefix)
            rva = int(matches[0]['rva'], 16)
            targets.append({'name': short, 'symbol': matches[0]['name'], 'rva': rva,
                            'bytes': list(pe.get_data(rva, 16)), 'spatial': short == 'spatial_renderer'})
        if not targets:
            raise ValueError('No matching --targets')
        raw = subprocess.check_output(['powershell', '-NoProfile', '-Command',
            '@(Get-Process audiodg | Select-Object -ExpandProperty Id) | ConvertTo-Json -Compress'], text=True)
        pids = json.loads(raw)
        if isinstance(pids, int): pids = [pids]
        if len(pids) != 1:
            raise RuntimeError('Expected exactly one audiodg.exe; found ' + repr(pids))
        report.update(pid=pids[0], frida_version=frida.__version__, targets=targets)
        speaker = AudioUtilities.GetSpeakers()
        report['default_endpoint'] = speaker.FriendlyName
        volume = speaker.EndpointVolume
        report['volume_before'] = {'mute': bool(volume.GetMute()), 'scalar': volume.GetMasterVolumeLevelScalar()}
        def sessions():
            return [{'pid': s.ProcessId, 'name': s.Process.name() if s.Process else 'System Sounds',
                     'state': s._ctl.GetState(), 'system': s._ctl.IsSystemSoundsSession() == 0}
                    for s in AudioUtilities.GetAllSessions()]
        report['sessions_browser'] = sessions()
        session = frida.attach(pids[0])
        report['messages'] = []
        def on_message(message, data):
            report['messages'].append(message)
        config = {'targets': targets, 'timeout_ms': (args.seconds * 2 + 4) * 1000,
                  'fingerprints': args.compare_loopback, 'input_only': args.input_only}
        source = Path(__file__).with_suffix('.js').read_text().replace('__CONFIG__', json.dumps(config))
        script = session.create_script(source)
        script.on('message', on_message)
        script.load()
        if args.compare_loopback:
            reference_exe = ROOT / 'build' / 'native' / 'loopback-fingerprint.exe'
            reference_path = args.output.with_suffix('.loopback.jsonl')
            reference = subprocess.Popen([str(reference_exe), str(reference_path), str(args.seconds * (1 if args.no_beep else 2) + 1)],
                                         creationflags=subprocess.CREATE_NO_WINDOW)
            report['loopback_reference'] = str(reference_path)
        time.sleep(args.seconds)
        if not args.no_beep:
            import winsound
            script.exports_sync.phase('browser_plus_system')
            winsound.MessageBeep(winsound.MB_OK)
            time.sleep(0.15)
            report['sessions_system'] = sessions()
            time.sleep(args.seconds - 0.15)
        report['trace'] = script.exports_sync.finish()
        report['volume_after'] = {'mute': bool(volume.GetMute()), 'scalar': volume.GetMasterVolumeLevelScalar()}
        report['status'] = 'complete'
    except Exception as exc:
        report.update(status='error', error=f'{type(exc).__name__}: {exc}', traceback=traceback.format_exc())
    finally:
        if script:
            try: script.unload()
            except Exception as exc: report['unload_error'] = str(exc)
        if session:
            try: session.detach()
            except Exception as exc: report['detach_error'] = str(exc)
        if reference:
            try: report['reference_exit'] = reference.wait(timeout=5)
            except subprocess.TimeoutExpired:
                reference.terminate()
                reference.wait(timeout=5)
                report['reference_exit'] = 'terminated after timeout'
        save()
    print(str(args.output), report['status'])
    return 0 if report['status'] == 'complete' else 1


if __name__ == '__main__':
    sys.exit(main())
