# Third-party software

The native capture package statically links the official, unmodified Frida 17.31.0 Windows x86_64 core and gum devkits. Frida is developed by Ole André Vadla Ravnås and the Frida contributors. Frida core and gum use the wxWindows Library Licence, Version 3.1, including its binary-linking exception. The original upstream notices are included under `licenses/`.

- Frida source and pinned submodules: https://github.com/frida/frida/tree/17.31.0
- Core source: https://github.com/frida/frida-core/tree/17.31.0
- Gum source: https://github.com/frida/frida-gum/tree/17.31.0
- Original devkits: https://github.com/frida/frida/releases/tag/17.31.0

The devkits include third-party components with their own copyright notices and licenses. In particular, the amalgamated headers contain GLib/GObject/GIO LGPL-2.1-or-later notices. Copies of LGPL 2.0 and 2.1 are included in `licenses/`. Original Frida core/gum headers, static libraries, and the application object files used to link this release are supplied in the companion `OmniStage-Gum-Relink-x64.zip` asset. The original headers preserve the included upstream copyright and licensing notices. See the pinned upstream source tree and submodules for component sources and build instructions.

To rebuild OmniStage from source, use the source archive for this release and follow `README.md`. `setup.ps1` verifies SHA-256 before extracting the official devkits. To relink this release's native capture DLL or controller, use `relink.cmd` in the companion materials with an x64 MSVC toolchain. Modified DLLs/controllers need their hashes regenerated and the controller/sender rebuilt before the normal integrity checks accept them.

Npcap is installed separately. Its driver, Packet.dll and installer are not included in these archives. Windows system libraries are supplied by Windows. The native runtime package does not bundle Python, frida-python, PyInstaller or the old Python object source.
