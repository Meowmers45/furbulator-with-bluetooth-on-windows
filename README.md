> [!IMPORTANT]
> This contains a development build. The latest stable version is available on [itch.io](https://furblord.itch.io/furbulator).

# furbulator

An emulator for the **Furby Connect** (Hasbro, 2016). It runs the toy's real firmware: both LCD eyes,
speech and sound, the sensors, the sleep mask and its hidden personalities, the factory test mode,
power-off and Bluetooth app commands including DLC uploads.

![furbulator](docs/screenshot.png)

- **Real firmware.** The GeneralPlus GPL162004A (unSP CPU) is emulated with its timers, interrupts,
  DMA, NAND and SPI flash, SDRAM, DAC, ADC and graphics engine. The firmware boots from its own
  internal ROM.
- **Both eyes, sound, microphone.** Live audio; a live microphone or a WAV file as input.
- **Inputs.** Antenna, tongue, tail, accelerometer (tilt, upside down, shake), sleep mask.
- **Bluetooth.** A console that sends the official app's commands, with replies decoded (bluefluff
  names). DLC upload, load and activate. On Linux, Windows and macOS the emulator can also advertise
  as a real Bluetooth LE "Furby", so phone apps and web tools can connect to it.
- **Debugger.** CPU (registers, stepping, breakpoints), memory viewer/editor, I/O registers, firmware
  state.
- **Static glitch tools.** A live detector for the "static glitch" (junk script, decoder overflow, flash
  map destroyed), a way to force it, and a repair that needs no reboot. Mod ROMs that guard against
  it are described in `docs/mod-rom.md`.
- **Fun panel (F3).** Controlled glitches while the toy keeps working: eye and sound corruption, and
  NAND / firmware corrupters with undo.
- **ROM packs.** One `.fcrom` file holds everything the emulator needs. `furbulator-romc` builds one
  from a NAND dump. A ready-made pack is attached to each release (see *Running*).
- **ROM Creator.** `furbulator-creator` mods ROM packs: eye art, sprites, palettes, sounds, and the
  firmware in C or assembly, with a built-in test Furby (`docs/rom-creator.md`).
- **DLC injection.** Build DLCs from your own sounds and art, or wrap a modded firmware, and inject
  them over the emulated Bluetooth link (`docs/dlc-injection.md`).

See `NOTICE.md` for the disclaimer and third-party notices.

## Downloads (itch.io builds)

Ready-to-run builds include the programs, the ROM pack, the firmware-as-C files the ROM Creator uses,
and the docs. Unpack and start `furbulator` (or `furbulator-creator`); the itch.io app offers both.

- **Windows:** 64-bit; one self-contained `.exe` per program, nothing else to install.
- **Linux:** x86_64 with glibc 2.38 or newer (Ubuntu 24.04, Linux Mint 22, Debian 13, Fedora 39 and
  later). SDL2 and the C++ runtime are built in; X11 or Wayland and PulseAudio, PipeWire or ALSA are
  used if present. The Bluetooth LE server needs GLib (installed on practically every desktop).
  For older distributions, build from source (below).
- **macOS:** 11 (Big Sur) or newer, Apple silicon or Intel. The Bluetooth LE server uses CoreBluetooth,
  which is part of the system; macOS asks for permission the first time it is switched on. Builds are
  not signed, so the first start needs right-click → Open (or *System Settings → Privacy & Security*).

## Downloads (GitHub Actions builds)

The [build workflow](.github/workflows/release.yml) makes the same folder for every platform and
attaches it to the [latest release](https://github.com/Meowmers45/furbulator-with-bluetooth-on-windows/releases/latest)
(`linux-x86_64`, `linux-arm64`, `windows-x64`, `macos-universal`; a push to `main` keeps them as the
run's artifacts instead):

- **Windows:** nothing to install, the `.exe` files carry SDL2.
- **Linux:** the SDL2 the build used, its X11/Wayland and audio libraries come along. The x86_64 build
  runs on Ubuntu 22.04 and newer.
- **macOS:** `furbulator.app`, Apple silicon and Intel, on macOS 14 or newer. The SDL2 it carries was
  built for macOS 14 (SDL's symbols only link from 14 when built against the Xcode 15 SDK's headers);
  with a newer SDL2 installed (14.4 and later come with 2.32), SDL finds it and loads that one instead
  of the copy it carries.

### Making a release
Push a tag: `git tag v1.1.0 && git push origin v1.1.0`. The four builds run, then one release is made
with the archives attached (a run by hand, from the Actions tab, does the same when given a version).

## Building

Needs CMake 3.16+ and a C++17 compiler. SDL2 is used if installed; otherwise the build downloads and
compiles SDL2 2.30.9 by itself (internet needed once). Everything else is bundled.

### Linux
```
sudo apt install build-essential cmake libsdl2-dev libglib2.0-dev   # both -dev packages optional
cmake -S . -B build
cmake --build build -j
./build/furbulator
```

### macOS
Needs the Xcode command line tools (`xcode-select --install`): CoreBluetooth needs the Objective-C++
compiler. Without SDL2 installed, the build fetches it. Built against the Xcode 15 SDK's headers, as on
macOS 14 and later, SDL2's symbols only link from macOS 14 on (that is what the release archives
target; Homebrew's SDL2, linked dynamically, does not care).
```
brew install cmake sdl2    # SDL2 and CMake optional: the build downloads SDL2 if it is missing
cmake -S . -B build
cmake --build build -j
./build/furbulator
```

### Windows (Visual Studio)
Install Visual Studio 2022 with "Desktop development with C++" (it includes CMake). Then, in a
"Developer PowerShell for VS 2022":
```
cmake -S . -B build
cmake --build build --config Release
build\Release\furbulator.exe
```
Or open the folder in Visual Studio ("Open a local folder") and build `furbulator.exe`.

### Windows (MSYS2 / MinGW-w64)
```
pacman -S mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja mingw-w64-x86_64-SDL2
cmake -S . -B build -G Ninja
cmake --build build
```

### A portable archive (the release builds)
`-DFURBULATOR_PORTABLE=ON` builds the programs with SDL2 linked in statically (SDL2 is then built from
source if it is only installed), wraps the emulator in `furbulator.app` on macOS (CoreBluetooth needs a
bundle with an Info.plist), and copies in the shared libraries they still load. `cmake --build build`
then `cd build && cpack -G ZIP`.
```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DFURBULATOR_PORTABLE=ON
cmake --build build
(cd build && cpack -G ZIP)
```

### Cross-compiling for Windows from Linux
```
sudo apt install g++-mingw-w64-x86-64-posix gcc-mingw-w64-x86-64-posix
cmake -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake
cmake --build build-win -j
```
The `.exe` files are self-contained (SDL2 and the C++ runtime are linked in). A cross build has no
Bluetooth LE server (it needs the Windows SDK's C++/WinRT projections), so build on Windows for it.

## Running

For Ubuntu guests on a Linux QEMU host, see [Running in a virtual machine](docs/virtual-machine.md).

Download `furby-connect.fcrom` from the [latest release](../../releases/latest) and put it in the
`roms/` folder (before building, the build copies it next to the program; or next to the program
itself). Or build your own pack from a NAND dump with `furbulator-romc` (below).

```
furbulator                       # uses roms/furby-connect.fcrom
furbulator my-furby.fcrom        # another pack (or drag and drop it onto the window)
```

The Furby wakes up, talks and plays on its own. Like the real toy it falls asleep after about a minute
without interaction and then switches itself off. Touch a sensor, tilt or shake it to wake it.

Settings and window positions are saved per user (Linux `~/.local/share/furbulator/furbulator/`,
Windows `%APPDATA%\furbulator\furbulator\`).

### Controls

| Key | Action |
|---|---|
| 1–4 | antenna (hold) |
| 5 | tongue (hold) |
| 6 | tail (hold) |
| 7 | test contact (hold) |
| U / arrows / K | upside down / tilt / shake |
| N | noise into the microphone (hold) |
| Z / P | sleep mask / cycle mask codes (personalities) |
| D | the firmware's LCD debug menu |
| R / Shift+R | reboot (keeps the Furby's memory) / reboot with fresh memory |
| T / Shift+T | factory test mode A / test mode selection |
| Space / F / Tab / S / M | pause / speed limit / engine view / screenshot / mute |
| F1 / F2 / F3 | key list / game controls / Fun panel |
| Ctrl+O / Ctrl+B / Ctrl+, / Ctrl+Q | open a ROM pack / Bluetooth / settings / quit |

These are the defaults: every key can be changed in **Settings → Keys** (click it, press the new key;
Esc cancels, Backspace removes it), and **Help → Keyboard Shortcuts** lists the current ones.

Everything is also in the menus. **Tools → Bluetooth** (or the Bluetooth button on the toolbar) sends app commands and installs DLCs.
**Debug** has the CPU, memory, I/O and firmware-state windows.

## Real Bluetooth (Linux, Windows, macOS)

**Tools → Bluetooth → LE Server → Start** (or `furbulator --ble-server `, with `hci0` on Linux) makes
the emulator advertise on this computer's Bluetooth adapter as **"Furby"**, with the same GATT service
as the toy. Then you can connect to it the way you would to a real Furby Connect:
- from a phone with the official app;
- with bluefluff;
- with the furby-web-bluetooth page in a Chromium browser on another device.

App commands, notifications, NordicWrite replies and DLC uploads (FileWrite, with packet ACKs) are
passed between the client and the emulated firmware.

- **Linux:** BlueZ (`bluetoothd` running) over D-Bus, with GIO (built when `gio-2.0` is found, see
  *Building*), and an adapter that supports the LE peripheral role; most USB Bluetooth 4.0+ adapters and
  built-in cards do. Tested with BlueZ's virtual controllers (`btvirt`): with a second controller acting
  as the phone, version queries, ImHere, app mode and a full DLC upload (141 KB, `24 05`
  FileReceivedOk) worked.
- **Windows:** Windows 10 version 1703 or newer, through the Windows Runtime's GATT server. Turn
  Bluetooth on (the program asks Windows to, if it is off) and the adapter must support the LE
  peripheral role: Windows 10 and 11 report that for most adapters; one that cannot has no server.
  Windows controls the
  advertisement's contents, so it carries the Fluff service UUID and the computer's Bluetooth name
  (apps that look for "Furby" by name will see the computer's name); Generic Access and Device
  Information come from Windows. The .exe is a GUI program: started from Explorer it opens a console
  window of its own for the log (Tools → Bluetooth → LE Server shows the same lines).
- **macOS:** macOS 11 or newer and any Mac with Bluetooth LE; CoreBluetooth is the system's own stack.
  macOS asks whether the program may use Bluetooth (System Settings → Privacy & Security →
  Bluetooth), and advertises the Mac's own name alongside the Fluff service UUID.
- **Cross builds:** the Windows and macOS servers are built on their own system with their SDK
  (C++/WinRT, CoreBluetooth); a cross build from Linux has none.

## ROM Creator

`furbulator-creator [PACK.fcrom]` opens a ROM pack for modding, in the style of the classic SNES ROM
editors: eye-art cels and sprites, palettes, sound clips (WAV in and out), animation editing, the
firmware as C or assembly, restore points and `.fcpatch` patches. **Test** boots the modded pack in a
built-in emulator. See `docs/rom-creator.md`. A modded firmware can go to an emulated Furby as a
firmware DLC (`docs/dlc-injection.md`).

## ROM compiler

`furbulator-romc` turns dumps into a `.fcrom` pack:

```
furbulator-romc NANDmainFLASH.BIN          # writes NANDmainFLASH.fcrom (drag a dump onto it on Windows)
furbulator-romc build -o my.fcrom --nand NAND.BIN [--gamecode GameCode.bin | --spi spi.bin] [--rom rom.bin]
furbulator-romc info my.fcrom              # list and verify
furbulator-romc unpack my.fcrom outdir     # back to separate files
```

A NAND dump is enough on its own: the compiler reads `GameCode.bin` from the NAND's filesystem and
recovers the internal ROM from the toy's save-slot memory dumps. The pack format is specified in
`include/furby/rom_pack.h` (zlib-compressed sections with CRC-32 checks).

## Accuracy

The chip's documentation covers most hardware. The rest was worked out from the firmware and is
labelled as such in the source:
- the Bluetooth chip's side of its link to the main chip;
- the eye panels' wiring;
- the backlight polarity;
- the sleep-mask readings;
- the wake-up source after power-off.

The cam motor (ears, eyelids, beak) is modelled only as far as its moves and the busy flag the
firmware waits on; nothing is drawn for it yet (how the eyelids follow it isn't known). Homing and
stalls are not emulated, so factory tests of the motor cannot be expected to pass. Graphics blending is not emulated. Speed is about real time on a 2011 desktop CPU.
`docs/technical-notes.md` has the full research notes.

## Q&A

### Is this AI slop?

No. AI (Claude) was used to build the frontend (user interface). The backend, including the emulation core, hardware research, and firmware reverse engineering, was entirely human-developed.

## License

furbulator's code is released under the MIT License (`LICENSE`). Bundled components and the included
ROM pack have their own terms (`NOTICE.md`).
