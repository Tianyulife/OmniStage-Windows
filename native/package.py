"""Build the standalone Windows GUI executable with all capture resources."""
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / '.packager'))
sys.path.insert(0, str(ROOT / '.deps'))
from PyInstaller.__main__ import run

if __name__ == '__main__':
    destination = ROOT / 'dist' / 'ost'
    work = ROOT / 'build' / 'native-helper'
    name = 'OST-ObjectSource'
    run([
        '--noconfirm', '--onefile', '--windowed', '--paths=' + str(ROOT),
        '--name=' + name, '--paths=' + str(ROOT / '.deps'),
        '--collect-all=frida', '--copy-metadata=frida',
        '--collect-all=zeroconf', '--collect-all=ifaddr',
        '--add-data=' + str(ROOT / 'capture_objects.js') + ';.',
        '--add-data=' + str(ROOT / 'audioeng_symbols.json') + ';.',
        '--distpath=' + str(destination), '--workpath=' + str(work),
        '--specpath=' + str(ROOT / 'build'), str(ROOT / 'native' / 'source.py')
    ])
