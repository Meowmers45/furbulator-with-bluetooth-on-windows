# Technical notes

> The research notes of the project furbulator came out of (its emu/README.md). They mention
> developer tools (`furbyemu`, `furby_tests`) and dataset paths (`datasets/`, `extracted/`)
> that belong to the research repository and are not part of this release.


A C++17 emulator of the **documented** Furby Connect hardware. A part is in
here only if a datasheet, an official manual, or verified reverse engineering
defines how it behaves. Everything else is left out on purpose and listed below.

```
cmake -S emu -B emu/build -G Ninja && ninja -C emu/build
ctest --test-dir emu/build          # 291 checks; dataset checks need ../datasets
emu/build/furbyemu                  # CLI usage
emu/build/furbulator                 # live window (needs SDL2); finds datasets + ROM itself
```

## Run Furbulator in a Linux VM

The VM launcher targets an **Ubuntu 24.04 amd64 cloud image** on a Linux QEMU host.
It copies the cloud disk into a new VM directory and builds `furbyemu` and the SDL2
`furbulator` window inside the guest. First boot needs Internet access for Ubuntu
packages. Supply your own `.fcrom` pack and an OpenSSH public key. The VM directory
includes a read-only cloud-init seed ISO with a copy of the pack and emulator source.

Install the host tools with APT on Ubuntu or Linux Mint.

```sh
sudo apt install qemu-system-x86 qemu-utils genisoimage openssh-client
```

Download the amd64 QCOW2 disk and verify it using the published checksums.
[Ubuntu 24.04 cloud images](https://cloud-images.ubuntu.com/noble/current/)

Create and start the VM from the Furbulator project root.

```sh
emu/tools/furbulator-vm create ./furby-vm /path/to/noble-server-cloudimg-amd64.img \
  ./furby-connect.fcrom ~/.ssh/id_ed25519.pub
emu/tools/furbulator-vm run ./furby-vm
```

The launcher tries KVM first and falls back to QEMU's software accelerator, TCG.
Use `--accel kvm` to require hardware acceleration or `--accel tcg` to select software
emulation. TCG can take longer to build and run the emulator. Use `--ssh-port PORT`
if loopback port 2222 is already in use.

Use a second terminal to wait for provisioning and run the CLI.

```sh
ssh -p 2222 furbulator@127.0.0.1 'cloud-init status --wait'
ssh -p 2222 furbulator@127.0.0.1 \
  'furbyemu boot --pack /opt/furbulator/furby-connect.fcrom --steps 100000'
```

If SSH is still starting, retry after the guest console reaches its login prompt. For
first-boot errors, inspect `/var/log/cloud-init-output.log` inside the guest. Pass
`-i /path/to/private_key` to SSH if the matching key isn't loaded or at a default path.

If the VM shuts down during provisioning, restart it and wait for cloud-init to
finish before retrying. Inside the guest, run `sudo dpkg --configure -a` and then
`sudo bash /var/lib/cloud/instance/scripts/runcmd`. If dpkg reports broken
dependencies, run `sudo apt-get -f install` before retrying. The provisioning
script prints `Furbulator is ready.` when the build and boot check pass.

Open the SDL2 window from a host desktop with X11 or XWayland. On Ubuntu or
Linux Mint, install Xephyr and xauth on the host.

```sh
sudo apt install xserver-xephyr xauth
emu/tools/furbulator-vm gui
```

The GUI command opens a nested display and forwards the guest window and input
over SSH. The nested display disables X11 shared memory so SDL2 can render
across the VM boundary. Pass the same `--ssh-port PORT` used with `run` if you
changed ports, `--identity KEY` if you use a non-default SSH key, or application
options after `--`. For audio output, use the CLI's `--wav` option and copy the
WAV out with `scp`. Real BLE requires an adapter available
to the guest and BlueZ running there. Shut down the guest with
`ssh -p 2222 furbulator@127.0.0.1 'sudo poweroff'` and start it again with
`furbulator-vm run` using the same VM directory.

## Real boot (`--boot real`)

`furbyemu boot … --rom extracted/rom/gpl162004a_rom_008000-017FFF.bin --boot real` resets the SoC and
lets the CPU run the internal ROM from its reset vector instead of the HLE:

- The ROM checks `0x7AE2`, `P_RAW_WAR`, the IOE15/IOE14 straps and the reset/interrupt status, then
  runs the documented boot order: NAND (ID `98 F1`, no `GPnandnand` tag), NOR probe at `0x20000`
  (nothing on CS0), SPI (RDID `C2`, 256 bytes to `0x3000` by DMA, `GPspispisp` header, copy to
  `0x050000`), and jumps to `0x050020` after 1.86 M instructions (77.5 ms emulated).
- **The result matches the HLE:** SDRAM is word-for-word identical at the jump, and the firmware then
  runs as before (idle loop `0x06CD8B`, video, nRF traffic).
- What it needed (all now modelled): DMA external-request mode for SPI TX/RX, the flash CS# on IOB4,
  `P_INT_Status1` reading 0 at reset (DAC status gated by FEMIEN), and `0x7AE2` bits 9:8 = 1. The last
  one is inferred from the ROM itself: any other value sends it to a power-down loop at `0xF810`.
  `0x7AE2` is in neither document.
- The ROM's own disassembly is in `extracted/rom/disasm/`.

## Release build (`tools/make_release.sh`)

The public repository (emulator core, the `furbulator` program, the `furbulator-romc` ROM compiler,
Dear ImGui and miniz, the ROM pack, MIT LICENSE and NOTICE) is assembled from this project by
`tools/make_release.sh [OUT_DIR]` (default `../furbulator-release`); the release-only files live in
`release/` (CMakeLists with SDL2 auto-download and Windows support, README, LICENSE, NOTICE, MinGW
toolchain file, screenshot). `furbulator-romc NAND.BIN` builds a pack from a NAND dump alone: it reads
`GameCode.bin` from the NAND's FAT volume and the internal ROM from the save-slot memory dumps
(`rompack::extract_from_nand`; 10 of 10 readable slot copies agree with the reference ROM).

## ROM pack (`.fcrom`)

One file with every dump the emulator needs. Format (version 1) in `include/furby/rom_pack.h`: a
32-byte header (`FURBYROM`, version, section count, CRC-32 of the section table), a 48-byte entry per
section (type, flags, offset, stored size, original size, CRC-32) and the section data, each optionally
zlib-compressed. Sections: info text, NAND raw dump (138,412,032 bytes), SPI NOR dump (1 MiB) or
GameCode.bin to place in an erased SPI NOR, internal ROM (131,072 bytes). Every section is size- and
CRC-checked on load; unknown section types are ignored, so later versions can add sections.

```
furbyemu pack furby-connect.fcrom --nand NANDmainFLASH.BIN --spi-from-image GameCode.bin \
         --rom gpl162004a_rom_008000-017FFF.bin [--name TEXT] [--level 0-9]
furbyemu info furby-connect.fcrom          # sections, sizes, CRCs; verifies everything
furbyemu unpack furby-connect.fcrom DIR    # back to the separate files (byte-identical)
furbyemu boot --pack furby-connect.fcrom --boot real ...
furbulator furby-connect.fcrom              # or --pack, File -> Open ROM pack, drag and drop
```

With this project's dumps, 139.5 MB of data becomes a 60.9 MB pack. Booting from it gives the same run
as the separate files (checked: identical CPU state and peripheral counters after 300 M instructions).
With no media options, furbulator uses the last pack opened, then `furby-connect.fcrom` next to the
executable or at the repo root, then the dataset files. Explicit `--nand/--spi/--rom` override a pack's
sections.

### Mod ROM: static glitch guard

`tools/make_mod_rom.py` builds `furby-connect-sgguard.fcrom`: the firmware with a patch that catches
the static glitch's junk script pointer, corrects it (SG-01: the name script becomes `F001`, so the
sequence returns to its parent and ends normally), and if a junk pointer survives 3 corrections, halts
with an error screen (SG-02: white text page, code and pointer on both eyes, sound off). The patch
is appended at `0x0C0000`; `FurbyMachine::sg_guard()` reads its signature and counters, and
`furbulator` and `furbyemu` report its events and skip the glitch warning on it. Details and test
results: `bonus/mod-rom.md`.

### Mod ROM: no visual glitch

`tools/make_novisglitch_rom.py` builds `furby-connect-novisglitch.fcrom`: the firmware with the speech
decoder's frame length bounded, which removes the cause of the eye static (the decoder overflow that wipes
the flash translation table, `bonus/static-glitch.md` §6.3). A bad clip rate word is replaced by 16000 at
the decoder set-up (`0x056286`), and a frame length of 0 or over 20 words is copied as 20 (`0x05624F`).
`--with-sgguard` combines it with the guard above (`furby-connect-novisglitch-sgguard.fcrom`).
`FurbyMachine::vis_guard()` reads its counters; `furbulator` (notice, *Firmware State*) and `furbyemu`
report its corrections, and the live monitor doesn't count a clamped length as an overflow. Details:
`bonus/mod-rom.md`.

## Live window (`furbulator`)

Built only when SDL2 is found. It boots the firmware and shows **both eyes** in real time, with a
**Dear ImGui** front end (bundled, unmodified v1.91.5 in `third_party/imgui`):

- **Look:** one dark theme shared with the ROM Creator (`tools/ui_theme.h`): a graphite palette with
  one blue accent, a system sans-serif font for the interface and a monospace one for hex, logs and
  registers (Noto Sans / DejaVu on Linux, Segoe UI / Consolas on Windows, Arial / Menlo on macOS;
  ImGui's built-in font when none is found).
- **Menu bar:** *File* (open ROM pack, screenshot, settings, quit) · *Emulation* (pause, real-time
  limit, reboot, reboot with fresh NAND, power on, production test, boot through the internal ROM or
  the HLE) · *Input* (accelerometer orientation and shake, sleep mask / personality codes, live
  microphone, noise, game controls) · *View* (eyes or the full 320×240 engine frame, window size 1–6×,
  eye backlight, toolbar, status bar) · *Tools* (Bluetooth, Controls, LCD debug page) · *Debug* (CPU,
  Memory, I/O Registers, Firmware State) · *Fun* (quick access; the full controls are in the **Fun
  panel**, F3 or the toolbar's *Fun* button: tabs *Effects*, *Corrupters* with a history of every
  corruption / undo, and *Static Glitch* with the monitor state, forcing and Stabilise; a pill row shows
  what is on, *Stop Effects* turns eye and sound corruption off, and the status bar / a dot on the
  toolbar button show active effects or corruptions not undone): controlled corruption while the toy keeps working
  normally (`tools/fun_glitch.h`): *Eye Corruption* writes 3 KB blocks of the flash's own audio (static)
  or other characters' eye art (scrambled tiles) into the eye's cel buffers ~10 times a second, as the real
  glitch does but without touching anything the firmware runs on; *Sound Corruption* works on the emulated
  sound output: crackle and filtered static bursts; *Garble*, constant rather than in bursts: every
  sample value mangled (sample-and-hold, bit flips scaled to the signal so silence stays silent,
  bit-crush; on Furby speech every frame is altered, similarity 0.95 at level 1 down to 0.55 at 10); and
  *Junk Decode*, a corrupted codec stream: in short windows while the Furby talks, 20 ms frames are
  G.722.1-encoded, bits flipped in them and decoded again, so the words come out garbled at their own
  loudness (a *Junk Harshness* setting 1-10 picks 0.2-4% bit errors: similarity to the clean words 0.87
  down to 0.44; errors only in the current frame, because errors in the context frame make the decoder
  mute the frame); level 1-10 for each (also `--fun-eyes off|static|tiles|mixed[:LEVEL]`,
  `--fun-sound off|crackle|garble|junk|all[:LEVEL[:HARSHNESS]]`). Checked:
  a minute at eye level 10 gives no glitch-monitor alarm and actions still run to `SequenceEnded`.
  *NAND Corrupter*: XORs a contiguous stretch (16 bytes to 4 MB, log slider; stops at the file's end) of
  a random file's data (any file, eye art `.CEL` or audio `.AMF`) with random bytes, in the emulated flash
  image. Data areas only, never the spare areas with the FTL's block tags, so the flash still maps
  correctly and the firmware just reads damaged file contents next time. Persistent across a reboot that
  keeps the NAND; *Undo Last Corruption* restores the original bytes (checked: byte-exact), and a
  fresh-NAND reboot clears everything. Checked: 64 KB of `Base.CEL` → no monitor alarm.
  *Firmware Corrupter*: XORs a stretch (2 bytes to 256 KB) of the running GameCode image at `0x050000`
  (what the CPU executes) with random values, in the code (functions, up to about `0x093000`), the data
  after it (tables, strings, scripts) or anywhere. Immediate and not persistent (a reboot reloads the
  image); *Undo* writes the original words back (byte-exact) while the CPU hasn't trapped. Seen: small
  hits often go unnoticed for a while (that code may not run), 64 KB of code gave either corrupted state
  (mode variable 53096) or an immediate CPU trap on an undefined opcode. Also in
  *Fun*, the real thing: Force Static Glitch re-sends the name command while the Furby
  talks, then writes the junk pointer directly, so it always happens; *Visual Static (Eyes)* also sets
  the speech decoder's frame length to the traced 4,085 words so the firmware's own copy overflows into
  the flash translation table and the eyes break up every time; also
  `--force-glitch SECONDS:N[:direct][:visual]`; *Stabilise Firmware* repairs a static glitch while the
  firmware keeps running, no reboot: the RAM the decoder overflow hit comes back from the live monitor's
  last healthy snapshot and the firmware's own stop routine ends the junk sequence, also
  `--stabilise SECONDS`; bonus/static-glitch.md §6.4) · *Help* (keyboard shortcuts, F1; About).
- **Toolbar:** Pause/Resume, Reboot (Power On when the Furby switched itself off), Eyes / Engine view,
  Sound, Real Time, Game Keys; on the right, the Controls and Bluetooth panels. Hidden from *View*.
- **Status bar:** a run-state badge (Running, Paused, Off, Stopped, Static glitch), emulated time,
  speed, firmware mode (and app state when not normal), personality, mask, backlight, and the last
  event (power-off, breakpoint, reboot, …) on the right.
- **Bluetooth** (Ctrl+B), in tabs: *Console*: send GeneralPlusWrite bytes (or raw link records) and a
  colour-coded log of what was sent and what the firmware answered (GeneralPlusListen, nRF requests;
  the `21` sensor stream optionally); *Commands*: presets (version, ImHere, app mode, sensor stream,
  debug menu, eyes on/off, slot info), antenna colour picker, trigger-action builder
  (`13 00 input index subindex specific`); *DLC*: inject, upload, build, slot commands; *LE Server*: the
  real Bluetooth LE server. A running DLC transfer shows its progress above the tabs.
- **Static glitch guard:** a GeneralPlusWrite `13 00 21 xx xx N` with N > 128 (an out-of-range name, the
  community's "static glitch") asks for confirmation before it is sent from the GUI (*Send anyway* /
  *Cancel* / *Don't warn again*); the terminal console, `--gp-cmd` and `furbyemu` print a warning instead.
  The outcome is watched live (`StaticGlitchMonitor`, 4 times a second, from firmware state only): junk
  script pointer (`0x4E38/0x4E39` high word > `0x03FF`), a junk clip in the speech decoder (bit-rate word
  `0x103E` not 16000/12000/9600), the player halted (junk pointer still for 5 s), the decoder's frame copy
  overflowing (`0x1047` > 20 words, RAM from `0x1235` overwritten), and the FTL block table at `0x1600`
  no longer matching the flash's block tags (every file read then lands on the wrong block: the eye static),
  plus flash writes after that (damage that may survive a reboot). The status bar badge shows the stage,
  the Bluetooth log gets a red line per escalation and a notice lists every flag and offers a reboot (with
  a fresh NAND if the flash was written); `furbyemu` prints each escalation. Switchable in Settings → Debug.
  Why each stage happens: `bonus/static-glitch.md` §6.3. Checked: no alarm in a plain 108 s run or the
  start-up table swap; name 157 at 20 s reaches "flash map destroyed" at 21.25 s (`furby_tests`).
- **Controls:** hold-to-press buttons for the antenna, tongue, tail, test contact and touch pads;
  orientation, shake, mic noise, sleep mask, reboot (kept or fresh NAND), power on.
- **CPU:** PC/SR/FR, editable R1–R4/SP/BP while paused, step / step 100 / step 1 ms, the words at PC,
  trap details, PC breakpoints (emulation single-steps while any are set).
- **Memory:** hex viewer/editor (double-click a value) for internal SRAM, I/O registers (latched values,
  no read side effects), SDRAM, the banked 22-bit CPU address space and the NAND image (bytes); go to
  address. I/O writes go through the bus (with the hardware's reaction) and are off until enabled.
- **I/O registers:** named registers (GPL162004A document, `*` = GPL162002A sibling) with live values,
  filter, optional editing.
- **Firmware state:** mode `0x53FC`, app state `0x4370`, personality `0x4FDF`, RTC and the 60 s
  inactivity timer, power, backlight, fade, sleep mask and its readings, accelerometer, sensors, BLE
  link flags, nRF/DAC/eye-frame counters, the cam motor (position, target, speed).
- **Settings** (General, Audio, Media, Keys, Debug) and the open tool windows are saved in the user's SDL
  pref folder (`~/.local/share/furbulator/furbulator/` on Linux; window positions in `imgui.ini` there).

**Keys** (when no text field has focus; these are the defaults, every one can be changed in
*Settings → Keys*: click a key, press the new one with Ctrl / Shift / Alt if wanted, Esc cancels,
Backspace unbinds; a key taken by another action is moved; only changed keys are saved, as
`key.<action>=<combo>` lines in `settings.ini`; *Help → Keyboard Shortcuts* lists the current ones):
Space pause, F real-time limit, Tab eyes ↔ engine frame,
S screenshot, M mute, hold **1–4** antenna (IOA8–11), **5** tongue (IOA12), **6** tail (IOA13), **7** test
contact (IOB14) (the firmware ignores them during the first ~35 s), U upside down, arrows tilt, hold K
shake, hold N mic noise, Z sleep mask, P cycle mask codes, D BLE `DB`, R / Shift+R reboot (NAND kept /
fresh), T / Shift+T production test mode A / selection window, F1 key list, F2 game controls, F3 Fun panel,
Ctrl+O open a ROM pack, Ctrl+B Bluetooth, Ctrl+, settings, **Ctrl+Q** quit (Q alone and Esc no longer quit).
**Game controls** (F2, *Input* menu or *Settings → General*; saved with the settings): hold arrows for the
antenna lines (Up / Down / Left / Right = IOA8 / 9 / 10 / 11), **Z** tongue, **X** tail, as the game DLCs
expect (furbdoom: forward, back, turn left / right; UnderFurb: Undertale's arrows / Z / X after its
calibration). While on, tilt and the Z sleep-mask key are only in the *Input* menu. The terminal still takes hex bytes + Enter as a GeneralPlusWrite (`raw …` = link
records). Command line: `--quit-after S --shot F.ppm` (emulator picture) and `--gui-shot F.ppm` (whole
window) run headless with `SDL_VIDEODRIVER=offscreen`; `--gp-cmd`, `--reboot-at`, `--mic`, `--mic-wav`,
`--mute`, `--hle-boot`, `--scale` as before. **R** rebuilds the machine (CPU, RAM, SDRAM and every
peripheral back to power-on state) and boots again, keeping the NAND contents (non-volatile on the toy).

**Sound:** the DAC output plays live (16 kHz stereo; SDL converts to the device) with dynamic rate
control: ~100 ms queued; the ratio follows the smoothed queue level (time constant ~1–2 s, so no warble)
within ±3 % (`--audio-stretch PCT` widens it: fewer gaps on a slow machine, at a lower pitch). Below
~97 % emulation speed gaps return with the default. **M** mutes. The
microphone input is silence unless `--mic` (live input device) or `--mic-wav F` is given; holding **N**
injects loud noise. **Accelerometer:** **U** toggles upside down, arrow keys tilt ~45° while held, hold
**K** to shake. Speed on the 2011 test CPU (AMD FX-4100): ~22–24 M instructions/s against the 24 M/s real time
needs (`--cpi 2`), i.e. ~90–100 %, and less when another heavy process shares the CPU module.
`furbyemu boot … --bench` measures it (batched `FurbyMachine::run`, the viewer's path).

**Both eyes:** the firmware renders one eye per frame into the 128×128 window at `0x706C/0x706E` and
sends it to one of two ST7735S panels: it pulls that panel's chip select low (IOC5 or IOC9, via
`F_06ADF1` in the routines at `0x07EE56` / `0x07EEB8`) and writes RAMWR (`0x2C`) to `0x705B`. The
viewer captures the rendered window at each RAMWR for the selected panel (`PanelTap`, `machine.h`) and
shows them as [IOC5 panel | IOC9 panel]; each updates about 22 times a second. Which panel is the left
eye isn't known. The images come from the MAME-derived sprite renderer; semi-transparent sprites are
drawn opaque (blending isn't ported), which shows up as dot patterns in some expressions.
Sample: `extracted/renders/both_eyes_3-25s.png`.

**Speed:** about 20 M instructions/s (≈97 % of real time) on a 2011 AMD FX-4100, so any newer CPU runs
it at full speed. `FurbyMachine` (`machine.{h,cpp}`) holds the whole board for both tools. Peripherals are
advanced lazily: before any I/O access, after an instruction that touched I/O, and when the next timer,
RTC or video event is due. Each peripheral reports its next event; timers do so exactly, while RTC and
video round down so the check is never late. The bus serves 4K-word pages backed entirely by plain RAM
through direct pointers, cleared whenever a chip-select register changes. Both are checked against the
old per-instruction stepping: identical SRAM, registers and statistics after 120 M instructions, and
byte-identical frames at 3–18 s.

## What is emulated

| Component | Files | Source of truth |
|---|---|---|
| u'nSP CPU, ISA 1.2 + 2.0 | `unsp.{h,cpp}` | `datasets/unsp-docs/unsp_isa-1.2.pdf` (encodings, flags, semantics); `unsp_programmer_s_guide.pdf` ch. 1.8.4 and 6 (2.0: R8–R15, `0xFF80` extended ops, BITOP `[A16]`, interrupts). Shift buffer SB is banked for user/IRQ/FIQ ("FIQ, IRQ and user routine has their own shift buffers", guide 2.3.2). |
| 22-bit word bus | `bus.{h,cpp}` | ISA 1.2 "Features" (4M words, 64 × 64K pages) |
| GPL162004A SoC shell | `gpl162004a.{h,cpp}` | GPL162004A datasheet v0.5: SRAM 28K words @ `0x0000–0x6FFF`, BM0–BM2 boot pins, PLL/crystal constants |
| Boot ROM (high-level emulation, HLE) | `boot_rom_hle.{h,cpp}` | GPL162004A Code Reference Manual (`datasets/generalplus-docs/`). Implements the documented flow: ISR forwarding to RAM `0x6FEA–0x6FFE`; NAND boot (ID table, `GPnandnand` in page 0 of blocks 0–9); NOR boot (`GPnornorno` @ `0x20000`); SPI boot (`0xC2` ID, `GPspispisp`, 256 B staged at RAM `0x3000`); header words → `0x7820–0x783E`; copy `Sector count × 512 B` to DesAddr; jump to DesAddr+0x20; halt signature `3337 4774 5A59 6824 1793` |
| I/O register file `0x7000–0x7FFF` | `gpl162004a.{h,cpp}`, `gpl_regs.inc` | Names: 17 from the GPL162004A code reference, the rest from the GPL162002A guide (flagged per register). Behaviour: `P_State` (`0x780F`) derived from `P_Clock_Ctrl` (`0x7807`), MCS reset value `0x003F`. Every other register is a plain latch. |
| Chip-select decoder CS0–CS4 | `gpl162004a.{h,cpp}` | CS0 base `0x20000` (GPL162004A code reference §3.3); CSn size = `(P_MCSn[15:8]+1) × 64K words`, windows back to back, type in `[7:6]` (GPL162002A guide §4.5). The physical bus is 26-bit (sibling DMA "26-bit addressing"); the CPU emits 22-bit addresses. |
| CPU bank switching `P_BankSwitch_Ctrl` `0x7810` | `gpl162004a.cpp`, `bus.h` (`cpu_translate`) | GPL162002A guide §4.6: CPU addresses `0x200000–0x3FFFFF` map to physical `Bank[5:0] × 0x200000 + offset`; reset value 1 (identity). Sibling rule, but the Furby firmware writes 1, 2 and 4 here, and its palette and sprite data are only found with this mapping. DMA and the graphics engine use physical addresses. |
| NAND flash controller `0x7848–0x785F` | `gpl_nand_ctrl.{h,cpp}` | GPL162002A guide ch. 17 (the Furby firmware uses the same addresses). Implemented: `P_NF_Ctrl` with the NFBF ready bit, `P_NF_CMD`, `P_NF_AddrL/H` (writing AddrH sends cycle 1, and cycles 2/3/4 if ADR2EN/ADR3EN/ADR4EN), `P_NF_Data` (8-bit), the REQF flag, ECC reset/check (error flags read "no error"). Wired to the TC58BVG0S3 command model. |
| DMA controller `0x7A80–0x7A9F`, `0x7ABE`, `0x7ABF` | `gpl_dma.{h,cpp}` | External-request mode (sibling 19.3, 19.5): one unit per request from the `P_DMA_SS` source, round-robin between channels, TCount by reads or (WRITEREQ) writes; request lines exist for SPI TX (9) and SPI RX (10). The boot ROM's SPI read uses it. GPL162002A guide ch. 19 (sibling base `0x7B80`). The base relocation is inferred: the firmware uses the identical channel layout and writes source-select `5` (sibling: "NAND Flash"). Implemented: software mode, word/byte packing, fixed and ±1 addressing, RS reset, the CHxIF/CHxBY flags. |
| GPIO ports A–D `0x7860–0x787B` (+ port E `0x7880–0x7883`, inferred) | `gpl_gpio.{h,cpp}` | GPL162002A guide ch. 5. Data/Buffer/Dir/Attrib and the documented pin table (output, inverted output, pull-up/down, float). External inputs can be driven, and pin changes are reported. Port E isn't in the sibling's list: it's placed by the A–D stride because the firmware drives `0x7881` bit 15 as the SPI flash CS#. |
| Timers A–D `0x78C0–0x78DC`, interrupt controller `0x78A0–0x78A8` | `gpl_timers.{h,cpp}` | GPL162002A guide ch. 6–7. Implemented: 16-bit up-counters with preload and the overflow flag; sources SYSCLK/2, SYSCLK/256, 32768, 8192, 4096, 2048, 1024, 256 Hz and Timer(X+1) cascade. `P_INT_Status1/2` mirror the flags; `P_INT_Priority1/2` route each source to FIQ or IRQ3/IRQ4 (level-triggered). |
| RTC `0x7920–0x7926`, `0x7934–0x7937` | `gpl_timers.{h,cpp}` (`GplRtc`) | GPL162002A guide ch. 9. Implemented: H:M:S counting from RTCEN/HMSEN; half-second, second, minute, hour and alarm flags (write-1-to-clear) and enables; IRQ7 (HMS/alarm), IRQ6 (scheduler); `P_INT_Status2` mirror bits. The firmware's IRQ7 handler counts these half-second ticks. |
| Watchdog `0x780A/0x780B`, reset flags `0x7806`; chip reset | `gpl_watchdog.{h,cpp}`, `machine.cpp` (`chip_reset`) | GPL162002A guide 3.3, 3.5, 25.9. WDGEN/WDGS write-once, period 2 / 1 / 0.5 / 0.25 / 0.125 / 62.5 s, clear with Axx5 while enabled; any other clear value resets the CPU (WDE), a timeout resets the CPU or the system (WDGS). CPU reset: the CPU restarts at the reset vector, peripherals keep their state. System reset: every on-chip peripheral back to its initial state except SRAM and palette RAM. Chips outside the GPL162004A (SDRAM, NAND, SPI NOR, nRF and its BLE link, sensors) are never reset. The firmware uses it to reset on purpose (`0x8000` then `0xA000`) after activating or deactivating a firmware DLC: CPU reset; the internal ROM's reset code sees IOE15 still driven high and sits in its USB loop; 2 s later the timeout resets the system and it boots again (seen with `--boot real`; the HLE boot holds the CPU the same way). Modelling choices: see the header. |
| **MAME-derived (not documented):** cache control `0x7819`, video IRQ `0x7062/0x7063`, video DMA `0x7070–0x7072` | `gpl_mame_derived.{h,cpp}` | MAME `generalplus_gpl162xx_soc*.cpp` (BSD-3, D. Haywood), reverse-engineered for related chips, unverified for the GPL162004A. `0x7819` bit 1 self-clears. Frame blanking sets video status `0x801`, and enable/status drive IRQ5. Video DMA copies `size+1` words into sprite RAM (`0x7400 + (dest & 0x3FF)`) and reads back "not busy". Frame rate `--video-hz` (default 60) is an assumption. Disable with `--no-mame`. |
| **Internal ROM `0x008000–0x017FFF`** (`--rom`, `--boot real`) | `gpl162004a.{h,cpp}` (`GplInternalRom`) | Image from the Furby's own NAND: the `Slots/*.SLT` files are memory dumps of `0x000000–0x07FFFF` (byte offset = address × 2); this 64K-word range is identical in all 10 matching dumps (`extracted/rom/`). Verified against the code reference: vectors at `0xFFF5–0xFFFF` (RESET → `0xF000`, forwarders to the RAM goto slots `0x6FEA–0x6FFE`), the halt signature check, the documented NAND → NOR → SPI boot order. With `--boot real` it boots the firmware itself (see "Real boot"); it also holds the speech codec tables. Read-only. `furbulator` loads it and boots through it automatically. |
| **Bosch BMA222E accelerometer** on IOB10 (`--accel X,Y,Z`, `--no-accel`) | `bma222e.{h,cpp}` | Identified from the firmware: soft reset `14←B6`, range `0F←03`, then it reads register `0x00` and continues set-up only if it is `0xF8`, the BMA222E chip ID (Bosch Sensortec community; Linux `bmc150-accel-core.c`, kept in `datasets/bosch-bma222e/`). Register map and data format from that driver: 8-bit X/Y/Z in `0x03/0x05/0x07`, 64 LSB/g at ±2 g, range `0x0F`, soft reset `0x14`; the firmware burst-reads `0x02–0x07` ~56 times a second. The acceleration is an input; default 0,−1,0 g = upright. The orientation names come from the firmware itself: its LCD debug page (BLE command `DB`) prints `Or=Upright` for −Y, `Upsidedown` +Y, `LyingDownLeft` +X, `LyingDownRight` −X, `LyingDownBack` +Z, `LyingDownFace` −Z. (Before that check the default was +Y, i.e. the emulated Furby sat upside down.) Not modelled: the chip's interrupt engines and INT pins (their algorithms are in the datasheet, which isn't in the dataset). |
| **Microphone ADC** `0x7960–0x7964` (`--mic-wav F`; viewer `--mic`) | `gpl_adc.{h,cpp}` | GPL162002A guide ch. 16: `P_ADC_Setup`, manual conversion, `P_ASADC_Ctrl` (ASIF W1C, ASIEN, ASFF/ASFOV, OVER, ASFIL), 16-word auto-sample FIFO, IRQ1 (FIQ via Priority1 bit 7). **Inferred:** one mono sample per Timer C overflow (the firmware sets Timer C to 20 kHz right before enabling auto-sample and never enables the sibling's HQADC clock), 16-bit offset binary (`0x8000` = silence; the IRQ1 handler `0x08F25B` stores `|s − 0x8000|` as the sound level in `0x4377` while `[0x437A]` is set). Input: silence, a looped WAV, or a live microphone in the viewer. |
| Audio DAC channels A/B `0x78F0–0x78FF` | `gpl_dac.{h,cpp}` | GPL162002A guide ch. 10 (the firmware's IRQ0 handler tests `P_INT_Status1` bits 4/5 = AUDAIF/AUDBIF as named there). Implemented: 16-word FIFOs (2 × 16 in shared stereo, words alternating A/B as the guide describes), output held on underrun (FUDN), FIFO-empty level/flag (W1C, set when consumption drops below the level)/enable, IRQ0 or FIQ routing, CHB sharing A's FIFO (SSF+CHACFG, stereo pairs), SRC rates. **Inferred:** the rate with SRC off (`--dac-hz`, default 16 kHz, from the codec's 320-sample / 20 ms frames), and that B raises no interrupt under CHACFG (the firmware's B handler is an empty `retf`). `--wav F` captures the output. |
| **MAME-derived (not documented):** palette `0x7300–0x73FF`, sprite RAM `0x7400–0x77FF`, sprite renderer | `gpl_video_render.{h,cpp}` | MAME `generalplus_gpl162xx_soc_video.cpp` / `gpl_renderer.cpp`. Palette banked by `0x703A[3:2]` (1024 × RGB555, bit 15 transparent), sprite RAM banked by `0x707E`. Sprites and the four tilemap "pages" (MAME `draw_page`, register map `0x7000–0x702F`; the firmware's LCD debug menu uses page 2). Blending, vertical compression, mosaic, zoom/rotate and fade are not ported. `--frames PREFIX --frame-every S` writes 320×240 PPM frames. It is a diagnostic view of the engine's sprite layer, **not** the panel output. |
| SPI controller `0x7940–0x7945` | `gpl_spi_ctrl.{h,cpp}` | GPL162002A guide ch. 14. Implemented: master mode, 8-byte RX FIFO, RXIF/TXIF (with SMART), RXFULL/RXFOV, OVER, loopback, soft reset. Chip selects are GPIO pins: the SPI NOR on IOB4 (and, while driven, IOE15), the nRF51822 on IOB11 (see Assumptions). |
| SoC↔nRF51822 packet link | `nordic_spi_link.{h,cpp}` | **Inferred from the firmware disassembly**, not documented (no nRF firmware is available). IOB11 = nRF chip select, IOC11 = "data ready". Sessions are full duplex. nRF→GP: `[L]` + records `[len][cmd]…` (cmd 0–29, table `0x09A3C7`); an app GeneralPlusWrite is record 0, `[len][00][sub][bytes]`, dispatched by the app byte through `0x09A403`, whose 47 handlers match bluefluff's list. GP→nRF: `[L][channel][data]`, channel 0 = GeneralPlusListen. Inferred nRF behaviour: answers `0x01` ("nothing queued") when idle (the GP resends up to 40× on 0); answers request `03` with record 5 + a 6-byte ID (placeholder `C0 FB 00 00 00 01`), which the firmware puts in its ImHereSignal. Other nRF requests (`17`, `0E`, `14`, `0B`, `0C`, `1A`, `06`, `19 01`) are logged and get no reaction. See "Bluetooth" below. |
| TC58BVG0S3HTA00 NAND | `nand_tc58bvg0s3.{h,cpp}` | Toshiba datasheet: command table (00/30, 05/E0, 80/10, 85, 00/35, 60/D0, 90, 70, 7A, FF), 4-cycle addressing, status bits, ID `98 F1 80 15 F2` |
| GPR25L081B SPI NOR | `spi_gpr25l081b.{h,cpp}` | GeneralPlus datasheet v1.1: WREN/WRDI/RDSR/WRSR/READ/FAST_READ/DREAD/SE/BE/CE/PP/DP/RES/RDID/REMS, status register, BP protection table |
| EM639165 SDRAM | `sdram_em639165.h` | EtronTech datasheet: 4 banks × 2M × 16 (storage only) |
| GeneralPlus FTL (read) | `gp_ftl.{h,cpp}` | Our own reverse engineering, checked against the on-flash L2P tables (`docs/hardware-review.md` §5) |
| FAT32 (read, LFN) | `fat32.{h,cpp}` | Microsoft FAT spec |
| DLC container | `dlc.{h,cpp}` | Format seen in `tu003410.dlc`, `fu001680.dlc` and `Slots/*.SLT` |
| BLE "Fluff" interface | `fluff_ble.{h,cpp}` | bluefluff `doc/bluetooth.md`, `doc/nordic.md`, `doc/generalplus.md`, fluffd source |

## Deliberately not emulated

| Item | Why |
|---|---|
| Boot ROM paths other than SPI NOR boot (USB service loop, SDC, NAND-ROM, SPI-MCU, wake-from-halt) | Not exercised: the Furby boots from SPI NOR. With `--boot real` the ROM runs them as code if its inputs lead there; the HLE (default without `--boot real`) only reports them. |
| Peripheral behaviour (SDRAM controller, display/graphics engine `0x7000–0x707F`, SPU, ADC (microphone auto-sample IRQ1), UART, USB) | Register names exist (mostly from the sibling chip), but this chip's behaviour isn't documented. The registers latch writes. Reads of never-written registers are counted and reported. |
| Graphics engine blending and effects; the panel interface registers themselves (`0x7050–0x705B`, `0x706C–0x706F`, `0x7078–0x707B`) | No documentation. MAME covers the engine (sprites are ported) but not the panel interface. Which panel gets a frame is inferred from the firmware (IOC5/IOC9 chip selects + RAMWR, see "Live window"); the bus timing and pixel transfer to the panels are not modelled. |
| RTC scheduler (IRQ6) | Its interval table isn't needed yet. |
| CPU: DIVS, DIVQ | The manual gives the algorithm but not its effect on the registers. Executing one traps. |
| CPU: MULS with FIR_MOV on (N > 1), MULS crossing a page (MDS) | The data move and final pointers aren't fully specified. Traps. The firmware uses neither. |
| NAND controller: ECC parity values, checksum, 16-bit mode, interrupts | The parity bit layout and checksum algorithm aren't given. The parity registers read 0. |
| SPI: slave mode, clock timing, IRQ, SPI DMA; the second SPI device on IOB10 | The second device is unidentified; it gets the idle MISO level (`--spi-idle`, default `0xFF`, undocumented). |
| GPIO key-change latch, pin muxing; port E beyond the stride guess | Not documented for port E; the key-change latch and muxing aren't needed so far. |
| DMA: double buffer, transparency/sprite, time-out, IRQ; external requests from sources other than SPI TX/RX | Not needed so far. |
| Timers: CCP (capture/compare/PWM), TimeBase and EXTA/EXTB sources, both clock groups active at once, Timers E/F | Not specified (how the groups combine) or not needed so far. |
| CPU cycle timing | Wait states (PM/DM) for this board are unknown. The core counts instructions instead. |
| nRF51822 firmware | Not dumped. `NordicBridge` models only the documented Nordic replies. The SPI link framing is inferred (above), but the nRF's side of it (what `03 19 01`, sent repeatedly by the GP, means; replies; timing) is unknown. |
| LCD panels, motor encoder and home switch, antenna LED driver, sleep-mask port | No controller or part documentation. The daughterboard link is modelled for the touch pads and the cam motor's moves and busy bit (see "Inputs"); stalls, homing and the LED are not, and other writes are only recorded. |
| SPI OTP/security register, RDDMC | Their contents aren't documented. |
| NAND/SPI timing, bit errors, wear | Not modelled: operations complete instantly and ECC always reports "no error". |

## Assumptions about the board and model

- **SDRAM is attached to CS1** (`furbyemu boot --sdram-cs 1`, the default). With the Furby's header values, CS1 starts exactly at the image's DesAddr `0x050000`, and SDRAM is the only RAM on the board. The chip-select wiring itself hasn't been traced.
- **Some register rules come from the GPL162002A sibling chip:** the `P_State` and `P_MCSn` layouts, and the register names marked `src 2`.
- **`--spi-from-image GameCode.bin` builds the SPI flash from `GameCode.bin`** at offset 0. Whether the real SPI holds the same bytes is unverified, because the only dump is a bad read.
- **The header's sector count (3440 × 512 B) is larger than the 1 MiB SPI chip.** The SPI model's READ wraps, so the tail of the copy repeats the image.
- **The NAND and DMA controllers follow the sibling chip,** and the DMA base address is inferred. DMA byte packing puts the first byte in the low half of the word, which the guide doesn't specify. The Furby's NAND stores no controller ECC, so the missing parity values don't matter here.
- **SPI chip selects.** The SPI flash's CS# is **IOB4**: the code reference puts the SPI boot interface on IOB[7..4] and the internal ROM drives IOB4 around its flash commands. The firmware never pulls IOB4 low; for its flash commands (`F_077FF9`/`F_077FE9`, RDSR wait `F_078152`) it toggles IOE15 (`0x7881` bit 15). IOE15 can't be the flash's only CS# (it's the USB-download strap, low at reset), so its role is unresolved; the model lets the flash answer on IOE15 only while IOE15 is driven as an output. (Earlier versions put the flash on IOB11, then on IOE15 alone; both were wrong.) IOB11 is the nRF51822 link. IOB10 selects the BMA222E accelerometer (see its row above). Port E's address (`0x7880`) is inferred from the A–D stride. A floating GPIO input reads 0, which is the model's choice.
- **The 128×128 eye crop is inferred.** The firmware writes `0x706C–0x706F = 0000, 0080, 0000, 007F`, which looks like a window of x 0–128, y 0–127 on the engine's 320×240 screen. The renders in `extracted/renders/` crop that region.
- **CPU speed is an assumption.** The core counts instructions, and `--cpi N` (default 2) converts them to SYSCLK cycles for the timers. SYSCLK is 48 MHz with `P_Clock_Ctrl.FAST` set (sibling 3.4). The firmware's Timer B settings come out at exactly 500 Hz under that clock.
- **`--pulse-irq LINE:HZ` is the user's own assumption,** like `--io-force`. It injects a periodic interrupt for exploring past an unmodelled source (`8` = FIQ).
- **`--io-force ADDR=VAL` overrides are the user's own assumptions.** The tool prints them before running.

## Interpretations (documented sources disagree or are silent)

These are in the code comments too:

- **A16 store form (`W=1`) operand order.** The A16 store form computes `[A16] = Rs op Rd`, because Table 2.4 says "X is Rs" and NEG is defined as `[A16] = -Rd`. The manual's syntax line says `Rd op Rs`, which contradicts that. The 2.0 `Ext A16` store form follows the same rule.
- **Short-branch target.** The target is relative to the address after the branch, using the manual's convention that "PC" is the already-incremented value, the same convention CALL uses for its pushed return address.
- **2.0 extended PUSH/POP.** The official table marks `W` and `Rx` as "x". `W`=1 push, 0 pop; N = SIZE (0 = 8); push stores R8+Rx downwards, **pop loads R8+Rx+1 upwards** (wrapping in R8–R15). The pop rule is MAME's (`unsp_extended.cpp`) and the firmware confirms it: its DAC refill pairs `A220` (push R9, R8) with `2E20`, which must restore R8, R9. An earlier version used "RH = R8+Rx" for both, which only agreed for the 8-register `8E20`/`0E20` pair and silently corrupted R8/R9/R14/R15 on every audio interrupt.
- **MULS (inner product).** The ISA manual's example gives `MR = X1*C1+…+XN*CN` (assignment), while the programmer's guide table (symbols lost in the PDF) reads "MR + [Rd][Rs] MR". The firmware's subband filter at `0x056367` runs MULS back to back, storing R4 each time without clearing MR, which only works with assignment; it also rewinds Rd by N after each MULS and walks Rs in steps of N, so both pointers advance by N. MAME agrees on both points. Guard bits go to SB and S flags overflow, as the ISA text says (MAME sets SB to 0).
- **ASROR, LSLOR, LSROR.** The text only says the shifted bits are ORed into R3/R4. These follow the one rule that makes both of the manual's worked examples correct 32-bit shifts (the DIVQ set-up `R4=R4 LSL R1; MR\|=R3 LSL R1`, and `R3=R3 LSR R1; MR\|=R4 ASR R1`). Left: `R3 = Rd<<n`, `R4 \|= ` the bits shifted out. Right: `R4 = Rd>>n`, `R3 \|= ` the bits shifted out. The Furby firmware uses LSLOR.
- **Carry after multi-cycle ASR/LSL/LSR.** The manual marks C as affected but never says how, so C is left unchanged. ROL and ROR do define it ("drop bit placed at carry"), and they implement it.
- **SPI protection levels.** The protected-area table's block counts ("3blocks", "4blocks") disagree with its block ranges, so the explicit ranges are used.
- **SPI behaviour the datasheet doesn't cover.** RDID repeats `C2 20 14` (matching the furbhax dump) and READ wraps at the end of the array.
- **DLC-announce packet.** `0x50` follows fluffd, which actually works: `50 00 size[3] slot name[12] 00 00`. bluefluff's doc puts the `00` after the size.

## CLI

```
furbyemu nand-info <nand_raw.bin>              # NAND ID/status via command cycles, FTL + FAT summary
furbyemu ls  <nand_raw.bin> [path]             # list FAT32 directory (rebuilt through the FTL)
furbyemu cat <nand_raw.bin> <path> <out>       # extract one file
furbyemu dlc <file>                            # DLC / slot section table, sound clips, cels, Adler-32
furbyemu dlc-build OUT.dlc (--base IN.dlc | --firmware GameCode.bin|PACK.fcrom)
              [--clip N=F.wav]... [--cel N=F.png[@PAL]]... [--section NAME=FILE]...   # make a DLC
furbyemu spi-info <spi.bin>                    # RDID via command cycles + blank/garbage check
furbyemu soc-reset                             # SoC reset without boot ROM; shows the unmapped vector read
furbyemu boot [--nand raw.bin] [--spi spi.bin | --spi-from-image GameCode.bin] [--sdram-cs N]
              [--steps N] [--cpi N] [--trace-io] [--usb] [--spi-idle V] [--io-force ADDR=VAL]...
              [--pulse-irq LINE:HZ] [--dump-sram F] [--dump-sdram F] [--last-pcs N]
              [--video-hz HZ] [--no-mame] [--save-nand F] [--gp-cmd SECONDS:HEX]...
              [--frames PREFIX --frame-every SECONDS] [--input PORTPIN=LEVEL@T0-T1]...
              [--watch HEXADDR]... [--caller-of HEXADDR]... [--dac-hz HZ] [--wav F]
              [--dump-unmapped F] [--rom F] [--boot hle|real] [--report-pc HEXPC]...
                                               # HLE boot ROM, then run the booted firmware
                                               # --input A8=0@5-6 holds IOA8 low from 5 s to 6 s
                                               # --watch logs memory accesses with the PC;
                                               # --caller-of counts return addresses on entry
                                               # --gp-cmd 8:14FF0000 sends a GeneralPlusWrite
                                               # (bluefluff bytes) at t = 8 s; replies printed
                                               # --nrf-records T:HEX sends raw link records
furbyemu run <words.bin> --load A --entry A [--steps N] [--isa 1.2|2.0] [--trace]
                                               # bare CPU + 4M-word RAM, for test programs
```

## Current status with the Furby firmware

```
furbyemu boot --nand datasets/furbhax/firmware/extracted/NANDmainFLASH.BIN \
              --spi-from-image extracted/nand/fs/GameCode.bin --trace-io
```

1. **Boot flow:** the NAND ID `98 F1` is supported, but blocks 0–9 have no tag. NOR has no tag. SPI matches `GPspispisp`, the header is applied, 880,640 words are copied to `0x050000`, and the CPU jumps to `0x050020`.
2. **Start-up code:** it sets SP to `0x6FE9` and the `P_RAW_WAR` timing register, waits on `P_State`, then programs `P_PLLN = 0x0020` and `P_Clock_Ctrl = 0x8418`.
3. **First stop:** it waits forever on undocumented `0x7819` bit 1.
4. **With `--io-force 0x7819=0` (your assumption):**
   - It sets up GPIO and SPI and runs code from internal RAM.
   - It drives the NAND controller: reset, then ID read (`98 F1 80 15 F2`).
   - It reads the spare tags of every block, and reads pages by DMA. That comes to 1,271 DMA transfers, 8,260 NAND commands and about 2.6 M bytes.
   - **SPI:** it reads 516 bytes from the SPI NOR through the SPI controller, and sends 6 bytes to the unmodelled device on IOB10.
   - **Display:** it initialises the eye display through undocumented registers. It writes `0x705B` with what look like TFT commands (`2B`/`2C`), plus `0x7050`, `0x7062/63` and `0x707F`, and toggles port C control lines.
   - **Timers and interrupts:** it programs Timer B/C (`0x78C8`, `0x78CA`, `0x78D0`, `0x78D2`) and the interrupt controller (`0x78A0–0x78A5`), then enables IRQ/FIQ.
   - **Interrupts:** it fills the RAM trampoline slots `0x6FEA–0x6FFE` with `GOTO`s to its handlers, exactly as the boot ROM manual describes. The Timer B FIQ then runs at 500 Hz.
   - **Where it stops:** it idles at `0x06CD8B`, comparing the RAM variables `0x5A45` and `0x5A46`. Only the **IRQ5 handler** advances them (it calls `0x06D412`, which increments `0x5A46`). On the sibling chip IRQ5 carries the TFT frame-end interrupt, so this is a display-frame tick, and that source is undocumented here (`0x7062/0x7063` look like its enable/ack).
5. **With `--pulse-irq 5:60` as well (your assumption):** it runs 600 M instructions (about 25 s emulated) without faulting. It keeps loading assets (13,261 NAND commands, 4,335 DMA transfers) and also writes 2.45 MB to the in-memory NAND.

### Without any user overrides (current default)

```
furbyemu boot --nand datasets/furbhax/firmware/extracted/NANDmainFLASH.BIN --spi-from-image extracted/nand/fs/GameCode.bin --steps 900000000
```

- **It runs with no overrides.** The MAME-derived `0x7819` and video IRQ replace `--io-force` and `--pulse-irq`.
- **Interrupts in use:** the Timer B FIQ (500 Hz), the video IRQ5 (frame tick) and the RTC IRQ7 (half-second counter at `0x549E`) are all serviced. It runs 900 M instructions (37 s emulated) with no fault.
- **The main loop is a GeneralPlus command processor.** At `0x0598xx–0x059Bxx` it takes records from the ring at `0x552D`, which is filled from the nRF over SPI, and dispatches through the jump table at `0x09A403`. (An earlier version of this file called it a bytecode interpreter fed by nothing.)
- **It draws the eyes without any input.** From about 2.5 s emulated, sprite RAM holds four 64×64 sprites (6 bpp = 64 colours, attr `00F2`) tiling 128×128, and the palette has 64+ entries. The firmware animates idle looks and blinks (`extracted/renders/eye_sequence_0.5s.png`, one frame every 0.5 s). Before CPU bank switching was implemented, palette and graphics reads through the `0x200000` window hit the wrong memory, so sprite RAM and palette only ever received zeros.
- **Bluetooth commands:** see "Bluetooth" below; the firmware answers them the way bluefluff saw a real Furby answer.
- **Start-up modes.** The firmware runs a mode machine (current `0x53FC`, requested `0x53FD`, handlers in the far-pointer table `0x09C4CE`, 11 modes × 3). It starts in mode 2 (mode 10 if `[0x4FD7]` = 1), plays a wake-up sequence (motion commands with fixed waits plus speech) and moves to mode 3 when it ends. That needs the speech player to finish, which needs the DAC interrupt: with the DAC model the switch happens at 35.1 s; without it the firmware stayed in mode 2 for ever.
- **The NAND writes are FTL housekeeping.** The firmware writes 2.45 MB to NAND, but the FAT volume afterwards is byte-identical file-for-file (checked with `--save-nand`).

### Brightness, backlight and power-off (inferred from the firmware)

- **Fade / saturation:** the graphics engine's fade register `0x7030` (MAME: "brightness"; its value
  is subtracted from each 8-bit colour channel) and saturation `0x703C` are applied by the renderer as
  in MAME. The firmware fades through `F_079351`/`F_079377` (requests) and `F_06CF3F` (writes).
- **Eye backlight = IOB13.** `F_08E64F(on)` drives it; the BLE command `CD 01` sets it high and replies
  `20 17` LcdEyesOn, `CD 00` sets it low and replies `20 18` LcdEyesOff (the fan wiki: "cd00 turns off the
  LEDs in the eyes until Furby speaks again"), so high = lit (inferred). The sequence player also switches
  it (`F_07BAFD`): after power-on it stays low until the wake-up sequence turns it on at about 21.6 s.
  furbulator shows the eyes at 8 % brightness while it is off (`FurbyMachine::backlight()`).
- **Power-off goes through the nRF.** The shutdown routine `F_0919C5` (stop sound, flush storage, link
  request `13` + 2 bytes, then request `0D`) runs from sleep mode 1 once nothing is playing, and test A21
  sends `0D` directly and retries it every second while it is still running. So the always-powered nRF51
  cuts the GP's supply; the emulator stops the CPU on `0D` (`FurbyMachine::powered_off()`; furbyemu prints
  "powered off" and ends the run). Checked: test A21 powers off at 16.4 s. What wakes a real Furby is
  decided by the nRF and isn't known; furbulator powers up again (a fresh boot, NAND kept) when a sensor key
  (1–7) is pressed or the Furby is tilted or shaken.

### Production test mode (inferred from the firmware)

Start-up (top-level app state 0, `F_07B6BD`, main loop `0x084770`) checks the test contact IOB14. If it
is high at power-on (and the tongue/tail aren't held), the firmware sends motor command 8, waits for the
motor, then opens a 2.5 s selection window: touching the contact again → app state 6 (mode A), tail →
7 (B), tongue → 8 (C), one antenna direction → 9 (D); nothing → normal start (state 1). Checked in the
emulator: the eyes show `TM A01 Select`, `TM B01`, `TM C01 LANGUAGE 000 …` and `TM D01 RF Test`, as the
Official Furby Wiki's "Furby Connect/Production Test Mode" page describes for a real toy (wire from the
battery-pack plate to the top-left battery contact; re-touch it to step through A01–A21). Viewer: **T**
(mode A, scripted), **Shift+T** (window; then 7/6/5/1–4), **7** steps tests. CLI: `--test-mode A|B|C|D`.
The motor controller (3-wire bit-banged link: CS IOC10, clock IOC6, data out IOC7, data in IOC8;
command `0x70` = read status, `0x20` = move, `0x73` = control) is modelled only as far as moves and the
busy bit (see "Inputs"); homing, the encoder and stalls are not, so the factory motor tests (A02, A10–A12,
B02) still can't be expected to pass.

### Real Bluetooth LE (GATT server: BlueZ, WinRT, CoreBluetooth)

`ble::GattServer` (`include/furby/ble_gatt_server.h`, `src/ble_gatt_server.mm`) exposes the Fluff service
as a Bluetooth LE peripheral. Three backends sit behind the same API, chosen at build time:
- **Linux:** BlueZ over D-Bus, with GIO (`GattManager1.RegisterApplication` + `LEAdvertisingManager1`),
  local name "Furby" and the Fluff service UUID, which is what bluefluff and furby-web-bluetooth look for.
  Runs its own GLib loop.
- **Windows 10 1703+:** the Windows Runtime GATT server (`GattServiceProvider`), on an MTA thread. The
  service UUID is advertised; the stack owns the advertised name (the computer's). Reads are answered
  from the last notified value (the platform wants an answer for every Read).
- **macOS 11+:** CoreBluetooth (`CBPeripheralManager`, Objective-C++ with ARC), on a dispatch queue. The
  Mac's own name and the Fluff service UUID are advertised; reads are answered likewise.

Client writes are queued and handled on the emulator thread:
GeneralPlusWrite → `queue_app_write`, NordicWrite → `NordicBridge` (reply on NordicListen), FileWrite →
`queue_file_data` (+ `09 02` on NordicListen every two packets when ACKs are on; cadence inferred).
GeneralPlusListen notifications are the firmware's channel-0 packets. `furbyemu boot … --ble-server
hci0`, `furbulator --ble-server hci0` or Tools → Bluetooth → LE Server (Windows and macOS use the
system's own adapter; the argument is ignored there).

Tested with BlueZ's virtual controllers (`btvirt -L -l2`, hci0 = Furby, hci1 = phone; bluetoothd doesn't
create a Device1 for its own other adapter, so the phone side used `gatttool -i hci1` over a direct LE
connection): all eight Fluff characteristics with the right properties; `FE` → `FE 04`, NordicWrite `01`
→ `01 19 00 00 00`, `20 06` → ImHere, `20 02` → `20 04`; DLC upload of `hacked.dlc` through FileWrite
(7,058 write-without-response packets) → `24 02`, `24 05` after 8.6 s, 3,529 packet ACKs.

### DLC upload (inferred link format, checked on the firmware)

The app uploads a DLC by writing `50 00 size[3] slot name[12] 00 00` to GeneralPlusWrite (fluffd sends
slot byte `02`), waiting for GeneralPlusListen `24 02` (ReadyToReceive), then writing the raw file to the
FileWrite characteristic 20 bytes at a time (bluefluff `doc/flashdlc.md`). On the link, the nRF forwards
each FileWrite packet as an app-write record with **sub-command 2**: `[len][00][02][data…]`
(`NordicSpiLink::queue_file_data`); the GP packs the bytes into its file buffer at SDRAM word `0x140000`
and counts them in `0x5399` (`F_07C1C4`). `ble::DlcUploader` does the app's part.

Checked with `furby-web-bluetooth/dlc/hacked.dlc` (141,142 bytes): `24 02`, all data, `24 05`
FileReceivedOk (4.5 s emulated in fast mode; ~35 s at the app's 20 bytes / 5 ms). The firmware stored it
in slot 13 (`72` → filled `0x2080`); `60 0D` → `DC 0D 01`, `61` → `DC 0D 02`, then active `0x2080`;
`73 0D` returns the name (`HACKED.D`) and size `02 27 56`. It is written to NAND: after saving the NAND
and booting from it, slot 13 is still filled and active. DLC content plays through action input 75
(bluefluff). CLI: `--dlc-upload SECONDS:FILE[:fast]` (furbyemu and furbulator). GUI: Bluetooth →
DLC (path, fast/app pace, progress, slot table from `72`, info/load/activate/deactivate/delete), or drop
a `.dlc` on the window. The panel reads the slot table before and after an upload and sets its Slot field to
the slot that filled (13 on the bundled ROM; slot 7 holds an active factory DLC, which is what input 75
plays until the new one is activated). Fast is the default; the app's pace is ~4 kB/s, minutes for a
Connect World DLC. `DC` replies are decoded from the firmware (`F_05DA1A`, called by the 60/61/62
handlers): `[DC][slot][status]`, status 1 loaded, 2 activated, 3 deactivated, 4 failed (Load: no file
for that slot; Activate: nothing loaded).

### Automatic DLC injection and the DLC builder

`ble::DlcInjector` does the whole job: `72` / `73` slot survey, deactivate the active DLC (its
extracted files leave `A:\Downloads`, which the load needs room for), delete slots holding the same
name, delete a slot if none is free and big enough (0–1: 2 MB, 2–7: 1 MB, 8–13: 512 KB), upload, find
the slot that filled, check its length and the Adler-32 the Furby reports, load (`60`, `DC NN 01`),
activate (`61`, `DC NN 02`). The firmware computes the Adler-32 itself; it matched every upload.
CLI: `--dlc-inject SECONDS:FILE[:slow][:noactivate][:keep]` (furbyemu), `--dlc-inject SECONDS:FILE[:fast]`
(furbulator). GUI: Bluetooth → DLC → Inject, or drop a `.dlc` on the window.
`furby::dlcedit` / `furbyemu dlc-build` make the DLC: replace sound clips from WAV files (any rate,
encoded to G.722.1; clips keep their length), cels from 64×64 PNGs (nearest colours of a palette),
whole sections, or wrap a GameCode as a firmware DLC (byte-identical to `fu001680.dlc` for the stock
GameCode). GUI: DLC → Build a DLC. Guide and findings: [`bonus/dlc-injection.md`](../bonus/dlc-injection.md).

**Firmware update model (inferred, `FurbyMachine::select_boot_image`, `--no-fw-update` turns it off):**
before every boot, while `A:\Downloads\Flags.bin` holds `P`, the boot ROM gets
`A:\Downloads\DLCCode.bin` in place of the boot flash's image. Activating a firmware DLC writes the
flag and resets; deactivating deletes it and resets, which only makes sense if the boot depends on it.
Nothing in GameCode reads them and the real boot flash is undumped, so this step is a model.

### Sleep mask and personalities (inferred from the firmware)

The sleep mask plugs into J5 and carries a resistor chain; fans select the unreleased personalities
by faking its voltages (Official Furby Wiki, "Furby Connect/Personalities"). The firmware side
(`F_080C80`, every ~1.5 s): if **IOE15** reads high (mask fitted), it averages 50 manual-ADC
conversions of line-in channel 0 three times: with IOA14/IOA15 both released (must be non-zero), with
IOA14 driven low (reading A) and with IOA15 driven low (reading B). The pair is matched (top byte ±2)
against the table at `0x09C849`:

| Entry | A | B | Result | Name (firmware asset table) |
|---|---|---|---|---|
| 0, 1 | `1C00`, `3800` | `A100` | sleep | Sleep, Sleep (backup) |
| 2 | `6200` | `A000` | personality 6 | Popstar |
| 3 | `8000` | `9F00` | 5 | Cat |
| 4 | `9B00` | `9B00` | 4 | Pirate (the only A = B pair; the wiki's Pirate is also equal) |
| 5 | `B100` | `9700` | 3 | Ninja |
| 6 | `C700` | `9400` | 2 | Princess |
| 7 | `E300` | `9100` | 1 | DJ |

Names are verified against the firmware's asset-path table at `0x09779A`, with
26 words per personality: 0 Base, 1 DJ, 2 Princess, 3 Ninja, 4 Pirate, 5 Cat,
6 Popstar, 7 DLC. `F_0864E5` indexes it as `0x097766 + (personality + 2) * 26`.
The order of names in a voltage list does not establish firmware IDs.

`FurbyMachine::set_sleep_mask(entry)` answers those conversions and pulls IOE15 high only while the
firmware drives IOB15 high: `F_080C80` sets IOB15 to output high and IOE15 to a pulled-down input before
it reads, and IOB15 low afterwards, so IOB15 is taken as the mask's supply (inferred, as in
`docs/hardware-review.md` §J5). At reset every pin is an input, so a mask fitted at power-on no longer
sets off the internal ROM's IOE15 strap check (high = USB service loop): before this, the real boot ROM
never started the firmware with a mask on. Checked (`furby_tests`): Popstar fitted at power-on boots
to wake-up (mode 2) and is reported (`MaskAdded`), sleep fitted at power-on goes to mode 10. Checked: entry 4
sets the personality variable `0x4FDF` (shown as `Personality=` on the debug page) to 4 within 0.5 s,
the eyes switch to different animations, and removing the mask returns it to 0 (`furby_tests`). The sleep
entry switches to mode 10 (about 1.5 s after fitting). The personality switch also resets the mood stats
(wellness 100 → 20, state `SickHungry`); the wiki reports personalities leaving Furbies "permanently sick".
Viewer: **Z** sleep mask on/off, **P** cycles none/sleep/Popstar/Cat/Pirate/Ninja/Princess/DJ. CLI:
`--sleep-mask E[@SECONDS]` (repeatable, −1 removes). Not modelled: the actual voltages (only the
firmware's expected readings are returned) and what IOE15 does besides mask detection.

### Bluetooth (app commands)

The app side of the Fluff GATT service is emulated at the byte level: a write to GeneralPlusWrite
(bluefluff's format, `doc/generalplus.md`) goes over the inferred nRF link to the real firmware, and
what the firmware sends back is printed as GeneralPlusListen notifications. Checked against bluefluff
(`furby_tests` covers the first four):

| Sent | Firmware answer | bluefluff |
|---|---|---|
| `FE` | `FE 04` | "`0x04` for me" |
| `20 06` | `22` + 18 bytes: the nRF's 6-byte ID, then mood values (`2D 0B 39 64` = Displeased 45, Tired 11, Fullness 57, Wellness 100, as on the debug page) | ImHereSignal, 18 bytes, "probably mood / personality" |
| `20 02` | `20 04` EnteredAppMode, then a `21` status | triggers `20 04` |
| `20 0D` (in app mode) | `21` + 7 bytes ~30×/s; the last three are the accelerometer (`00 C0 00` = −1 g on Y) | continuous accelerometer stream |
| `DB` | cycles the LCD debug menu (drawn on tilemap page 2): page 1 shows state, mood, orientation (`Or=`), wellness/fullness/displeased/tired/excited, FSM, BLE | 7 debug menus |
| at boot | `DC 07 02` | ReportDLC |

`20 0D` outside app mode only sets a flag; the stream is sent from state 25 of the firmware's state
machine. The NordicWrite characteristic (nRF's own commands) is `NordicBridge` in `fluff_ble.h`. There is
no real Bluetooth radio: commands come from `--gp-cmd`, the viewer console or the D key.

### Inputs (inferred from the firmware)

- **Six active-low inputs on IOA8–13.** Configured as pulled-up inputs (Dir 0, Attrib 0, Buffer 1) and scanned with debounce by `0x08DB2E`: stable state `0x0035`, press events `0x0036`, copied each pass of the sampler at `0x0618DE` to `0x437D`/`0x437E`.
- **One active-high input on IOB14** (pulled down), scanned by `0x08DB57` into `0x0039`/`0x003A`. IOB7 is configured the same way but never read.
- **What they are (inferred):** the production-test selection (below) maps IOB14 → mode A, IOA13 → B,
  IOA12 → C and any single one of IOA8–11 → D; the fan wiki's entry instructions for those modes are the
  test contact, tail, tongue and antenna. So IOA8–11 = antenna (four directions, which is which unknown),
  IOA12 = tongue, IOA13 = tail, IOB14 = test contact (a plate in the battery pack, touched to the
  battery). Earlier notes: the sampler only reacts outside modes 2, 8 and 9: two or more of IOA8–11 held together, IOA12+IOA13 held together (that path ends in an endless loop, probably power-off), an IOA13 press (`F_08D327`). A separate routine (`0x073ED4`) packs the six bits into a sensor mask (IOA13 → `0x10`, IOA12 → `0x20`, IOA9 → `0x40`, IOA11 → `0x80`, IOA10 → `0x100`, IOA8 → `0x200`). The furbhax slides list tickle/pet sensors, a tongue switch and an antenna joystick, but no pin mapping.
- In mode 2 (the first 35 s) presses are debounced and read but ignored; this is the firmware's behaviour, not a missing peripheral.
- **Capacitive touch pads (head, tummy, left side, right side)** sit on the daughterboard, behind a 3-wire
  link the firmware bit-bangs on port C (`Daughterboard`, `include/furby/daughterboard.h`): IOC10 chip
  select, IOC6 clock, IOC7 data out, IOC8 data in. A transaction is one command byte, then bytes written
  (`F_0708E0`) or read (`F_07095A`), MSB first, data valid on the rising clock edge. Command `C0` reads the
  pads: bit 0 head, 1 tummy, 2 left, 3 right. That comes from the firmware's own "TEST MODE - IO" screen
  (`F_086224`), which labels each result `HeadCap`, `TummyCap`, `LeftCap`, `RightCap`. The input sampler
  (`F_0618B9`) polls `C0` twice a second when `0x4374` is set and keeps an armed bit per pad in `0x4E87`:
  - head → `F_091D36`;
  - tummy → `F_0905B2`;
  - left → `F_0907B5` and right → `F_09087D`, each after a hold of more than 100 ticks;
  - left and right together → `F_090819`.

  Checked in the emulator, touching at 45 s against an untouched control (silent): each pad starts its own
  reaction script with sound. Head runs `005FE633`, tummy `005FE6E8`, either side `005FE7AA`, both sides
  `005FE838`.

  Which commands read is not encoded in the byte: the read set comes from the firmware's per-command
  routines (`F_070000`–`F_0707D9`). Unknown registers read 0, as before the model existed. Writes are
  recorded (`Daughterboard::written`): `31` is 3 bytes updated hundreds of times a minute (probably the
  antenna LED colour), `73` is a motor control command (`02` after a stall, `20` at start-up) and `20`
  moves the cam motor (below).

  Controls:
  - GUI: keys **8** head, **9** tummy, **0** left, **-** right (0 and - together = both sides), or the
    Controls buttons; Firmware state shows the pads and what the firmware read.
  - CLI: `furbyemu --touch head|tummy|left|right|sides@T0-T1`.

- **Cam motor** (`Daughterboard`, `include/furby/daughterboard.h`). One motor moves the eyelids, ears and
  beak through a cam; the factory test calls it "Cam Motor" ("GOTO HOME POS", "Home Not Found", "Motor
  Stall", "Position %d"). From the firmware's motor-script player (`F_088F0F`, `F_088FDB`, `F_089081`):
  - scripts are the personalities' `.MTR` files (Base: 146, Generic: 200), a table of offsets and then
    16-bit steps: bits 0–9 = time to the next step (×10 ticks), bits 10–13 = cam position (0–11, a
    loop), bits 14–15 = how to get there, sent as `20 DP`: 1 normal, 2 clockwise, 3 counter-clockwise
    (the factory "Manual Motor" test steps with `20 2P` / `20 3P`; docs/hardware-review.md §8), or 3 = end;
  - status `70`: bit 0 = still moving (at the end of a script the player waits for it), bit 1 = stall
    (the player sends `73 02` and retries; after 10 stalls it calls `F_0919C5(1)`), bit 7 read at `0x07BA7A`.

  Seen in a boot-to-sleep run (`20` writes against firmware mode): awake scripts come to rest at position
  3 and use 0–5 and 11; falling asleep goes to 6, alternates 8 / 7 (snoring) and stops at 10 before the
  power-off; wake-up starts at 8 / 10 and then goes 0, 11, 0, 3. The model moves the cam at a fixed time
  per position (100 / 60 / 40 ms by the high nibble: an assumption from before the hardware review showed
  the nibble is a direction; the model also still treats the positions as a line), sets status bit 0 until it arrives,
  never stalls, keeps bit 7 at 0 and starts at position 10 (where sleep left it). With the busy bit the
  firmware now waits for the cam: the same command sequence as before, the power-off 0.15 s later.

  Still not modelled: homing, the encoder, stalls.

  **Eyelids: open question, not drawn.** A Furby Connect has physical eyelids over the LCDs (an iFixit
  question about a 2016 Furby Connect has them "stuck closed" after "the thing that moves the eyes, and the
  actual eyelid itself, got detached"). How they relate to the rest is not understood yet:
  - which cam positions move the lids, and how far, isn't documented anywhere found so far;
  - the eye art draws lid states itself (drowsy eyes with the top cut off by a lid line, a thin "^" for a
    blink, round eyes when open), and in a boot-to-sleep run those don't follow the cam position: round
    open eyes at position 10, a blink at 4, drowsy eyes at 0, 1, 7 and 8.
  Two attempts were dropped: lids from a guessed cam mapping (positions 6–10 closed) and lids synced to the
  art's lid line. A measurement on a real toy (cam position against lid position) would settle it.

### Audio

- **Path:** the firmware's speech player (`[0x0060]` status values match the code reference's `SACM_Status`: `8000` stop, `0001` play) decodes into two 320-sample halves at `0x04B0`/`0x05F0`; the IRQ0 handler writes samples × volume (`[0x0064]`) to `P_CHA_Data` as L/R pairs.
- **Codec:** the decoder's stream header (bit rates 16000/12000/9600, bits per frame = rate/50, 320-sample frames, 7 kHz band, 14 regions, a differential region-power Huffman tree of 23 node pairs per region) has the structure of ITU-T G.722.1 (Siren7), as GeneralPlus's A1800 is reported to be.
- **It needs the internal ROM** (`--rom`). The decoder's constant tables are there (`0x8AA1–0x954B` so far: Huffman trees, MLT window, DCT matrices). Without the ROM they read 0, every Huffman lookup returns index 0 (the 14 region powers come out as a staircase of −12 steps) and the output is silence.
- **With the ROM it decodes speech:** no unmapped accesses remain, and the wake-up sequence produces about 4.5 s of sound with 97.5 % of its energy below 7 kHz (the codec's band edge), most of it in 0–2 kHz. Sample: `extracted/audio/wakeup_sequence_16k.wav` (mono, 16 kHz, DAC time; not compared with a real Furby).
- **Live sound and microphone:** see "Live window". With noise during the firmware's listening windows
  (41.4 s, 54.8 s, 93.1 s after boot here) the sound level reaches `0x4377`, but in a 100 s test it didn't
  change which sequences ran; what the firmware does with the level hasn't been traced.
- **Decoder verified against the ITU reference.** The codec is G.722.1 at 16 kbit/s: decoding the
  firmware's own input frames (captured with `--dump-at 056269 1235 20 F`) with the ITU-T G.722.1
  fixed-point reference decoder gives output correlating 0.9967 with the emulator's (`--dump-at 05626D
  1230 320 F`). In the 0–1 kHz band (78 % of the energy) they differ by 0.04 % of the signal energy;
  differences grow only in the high bands that G.722.1 fills with pseudo-random noise (the generator's
  seed/sequence evidently differs in GeneralPlus's variant). Sharp sample-to-sample steps occur at the
  same rate in both, so they are content, not distortion.
- **Played samples are exactly the decoded ones:** the DAC output equals the decoder's 320-sample frames
  × volume (`[0x0064]`), in order, nothing dropped (checked over two clips). An earlier DAC model had one
  shared 16-word FIFO and re-raised the empty flag while the CPU was filling it; it dropped about 2/3 of
  every refill, which made the speech sound garbled.
- **DAC "underruns" are idle time,** not starvation: the firmware leaves the DAC enabled between clips, and the amount decoded is the same at any `--dac-hz` or `--cpi`.

### Long runs: idle animation and glitch frames (investigated, partly open)

- **After ~90 s the eyes alternate between two images.** That's the firmware's idle state, not a hang:
  mode 1 since 65.7 s, last speech at 71.3 s, last motion sequence at 90.2 s, and from then on its loop
  only polls the busy checks (`F_065DF2`, `F_06F9B3`, `F_07B9F4`), which all report idle. What would
  start the next behaviour on a real Furby (microphone ADC IRQ1, the accelerometer-like device on IOB10,
  sensors, timers) is not modelled, so nothing does.
- **Occasional glitch frames** (about 20–26 in 38 s; seams at x/y = 64 between the four 64×64 sprites):
  they are frames where the firmware's sprite list flips only some of the lid sprites (attribute bit 2,
  e.g. top two `04F6`, bottom two `04F2`) for several frames in a row. Ruled out by measurement:
  bit 2 not being a flip (flip is right in most frames), capture timing (`--eye-deferred`: 23 → 20),
  a main-loop race (`--cpi 1`: 26), DMA double-buffer mode (bit 3 is NORM_I when written).
  How these partial flips should look on the real chip is not known.
- Diagnostics used: `--eye-log F [--eye-log-from S]` (every eye frame), `--eye-debug FROM TO` (sprite list
  and graphics base per capture), `--pc-hist FROM TO`, `--trace-from S`, `--no-hflip`, `--eye-deferred`.

### Display and rendering

- **The panels are Sitronix ST7735S drivers.** The firmware sends the standard ST7735S init through `0x705B` (`0x7050 = 0x2087` for a command, `0x20A3` for data): `11`, `B1–B4`, `C0–C5`, `36 C8`, gamma `E0/E1`, `3A 05` (RGB565), `29`, a column window `2A 0002..0081` and row window `2B 0003..0082` (128×128), then `2C`. It does this twice, once per eye.
- **No pixel data goes through `0x705B`.** It also isn't in any DMA transfer, and no 128×128 RGB565 frame exists in emulated memory (checked by an image-likeness scan of all SDRAM).
- **So the eyes are drawn by an on-chip graphics engine.** The firmware programs `0x7000–0x701B`, `0x7030`, `0x703A`, `0x7042`, `0x707E/F`. MAME's model of that engine fits what the firmware does: `0x707F = 0x006B` (QVGA, FREE addressing), `0x7042 = 0x2007` (sprites on, direct coordinates, 32 sprites), graphics base `0x702D:0x7022` set by `F_06D8AC`. With the MAME-derived sprite renderer, those values give coherent eye images. Even so, that's evidence the port fits, not documentation, and how pixels get from the engine to the panels is still unknown.
