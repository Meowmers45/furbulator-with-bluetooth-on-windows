// furbulator - the Furby Connect emulator: the emulated toy in a window: both eyes, sound, inputs, and a
// Dear ImGui front end (menu bar, status bar, settings and debug tools).
//
//   furbulator [PACK.fcrom | --pack PACK.fcrom] [--nand raw.bin] [--spi spi.bin | --spi-from-image GameCode.bin] [--rom rom.bin]
//     (with no media options it looks for the repo's datasets next to the executable:
//      <exe>/../../datasets/... and <exe>/../../extracted/nand/fs/GameCode.bin)
//             [--scale N] [--cpi N] [--video-hz HZ] [--gp-cmd SECONDS:HEX]... [--hle-boot]
//             [--mic] [--mic-wav F] [--mute] [--audio-stretch PCT]
//             [--quit-after SECONDS] [--shot FILE.ppm] [--shot-every S PREFIX] [--reboot-at S]
//
// What is shown is the MAME-derived renderer (gpl_video_render.h), NOT the real panel output,
// whose path is undocumented. The eye view crops 128x128 (the ST7735S window the firmware
// programs) at the origin held in 0x706C / 0x706E, an inference. The firmware renders one eye
// per frame and sends it to the panel whose chip select (IOC5 or IOC9) is low (PanelTap in
// machine.h); which one is the left eye is not known.
//
// Menus: File (screenshot, quit), Emulation (pause, speed, reboot, power, production test),
// Input (sensors, accelerometer, sleep mask, microphone), View (eyes / engine, scale, backlight),
// Tools (Bluetooth console, controls, settings), Debug (CPU, memory, I/O registers, firmware state),
// Fun (quick access to the Fun panel, F3: eye / sound corruption, NAND / firmware corrupters, static glitch).
// Keyboard (when no text field has focus):
//   Space pause, F real-time limit, Tab eyes <-> full engine view, S screenshot, M mute,
//   hold N noise into the microphone, U upside down, arrows tilt, hold K shake,
//   hold 1-4 antenna (IOA8-11), 5 tongue (IOA12), 6 tail (IOA13), 7 test contact (IOB14),
//   Z sleep mask, P cycle mask codes (personalities), D BLE command DB (LCD debug menu),
//   R reboot (NAND kept), Shift+R reboot with fresh NAND, T production test mode A,
//   Shift+T production test selection window, F1 key help, Ctrl+Q quit.
// The terminal also takes hex bytes + Enter as a GeneralPlusWrite ("raw .." = link records).
#include <SDL.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <new>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#include "furby/ble_gatt_server.h"
#include "furby/dlc_edit.h"
#include "furby/fluff_ble.h"
#include "furby/machine.h"
#include "furby/rom_pack.h"
#include "fun_glitch.h"
#include "keybinds.h"
#include "ui_theme.h"

using namespace furby;

#ifdef _WIN32
#include <windows.h>
#endif
#ifndef FURBULATOR_VERSION  // a build outside CMake
#define FURBULATOR_VERSION "unknown"
#endif

namespace {

int usage() {
  std::fputs(
      "usage: furbulator [PACK.fcrom | --pack PACK.fcrom] [--nand raw.bin (--spi spi.bin | --spi-from-image GameCode.bin)]\n"
      "                 [--rom rom.bin]\n"
      "                 [--scale N] [--cpi N] [--video-hz HZ] [--sdram-cs N] [--gp-cmd SECONDS:HEX]... [--hle-boot]\n"
      "                 [--mic] [--mic-wav F] [--mute] [--audio-stretch PCT]\n"
      "                 [--quit-after SECONDS] [--shot FILE.ppm] [--shot-every S PREFIX] [--reboot-at S]\n"
      "                 [--gui-shot FILE.ppm]   (whole window incl. menus and tool windows, saved at exit)\n"
      "                 [--dlc-upload SECONDS:FILE[:fast]]   upload a DLC like the app\n"
      "                 [--dlc-inject SECONDS:FILE[:fast]]   inject: make room, upload, check, load, activate\n"
      "                 [--force-glitch SECONDS:N[:direct][:visual]]  force the static glitch (name 129/131/157/159;\n"
      "                                          visual: also overflow the decoder so the eyes break up)\n"
      "                 [--stabilise SECONDS]   repair a static glitch live, without a reboot\n"
      "                 [--fun-eyes off|static|tiles|mixed[:LEVEL]] [--fun-sound off|crackle|garble|junk|all[:LEVEL[:HARSH]]]\n"
      "                                          controlled eye / sound corruption (the toy keeps working; level 1-10)\n"
      "                 [--ble-server [ADAPTER]]   real Bluetooth LE: advertise as \"Furby\" (Linux takes an adapter,\n"
      "                                          e.g. hci0; Windows and macOS use the system's)\n"
      "                 [--version]              print the version\n"
      "Menus and Help -> Keys list the controls; settings are saved in the user's SDL pref folder.\n",
      stderr);
  return 2;
}

constexpr unsigned kEye = FurbyMachine::kEyeSize, kGap = 8, kEyesW = 2 * kEye + kGap;

// Unlit LCD: the picture is still there but only faintly visible. With the backlight off
// (IOB13 low, FurbyMachine::backlight) the eyes are shown at this fraction of their brightness;
// powered off, they are black.
constexpr unsigned kUnlitPercent = 8;

uint32_t dim(uint32_t c, unsigned pct) {
  return (((c >> 16) & 255) * pct / 100) << 16 | (((c >> 8) & 255) * pct / 100) << 8 | ((c & 255) * pct / 100);
}

void compose_eyes(const FurbyMachine& m, bool backlight_effect, std::vector<uint32_t>* out) {
  out->assign(size_t(kEyesW) * kEye, 0x16181D);  // the gap between the eyes: window background
  unsigned pct = 100;
  if (m.powered_off()) pct = 0;
  else if (backlight_effect && !m.backlight()) pct = kUnlitPercent;
  for (unsigned y = 0; y < kEye; ++y)
    for (unsigned x = 0; x < kEye; ++x) {
      uint32_t a = m.eye[0][y * kEye + x], b = m.eye[1][y * kEye + x];
      if (pct != 100) {
        a = dim(a, pct);
        b = dim(b, pct);
      }
      (*out)[size_t(y) * kEyesW + x] = a;
      (*out)[size_t(y) * kEyesW + kEye + kGap + x] = b;
    }
}

bool exists(const std::string& p) { return std::ifstream(p).good(); }

int fail(const std::string& msg) {
  std::fprintf(stderr, "furbulator: %s\n", msg.c_str());
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "furbulator", msg.c_str(), nullptr);
  return 1;
}

// ---- settings (key=value file in the SDL pref folder) ----
struct Settings {
  int scale = 4;
  bool realtime = true, muted = false, hle_boot = false, full_view = false, backlight_effect = true;
  bool status_bar = true, toolbar = true, log_ble_to_terminal = true, show_nrf_requests = true, show_sensor_stream = false;
  bool warn_glitch = true, detect_glitch = true;  // static-glitch warning before sending / outcome check
  bool ble_autostart = false;                     // start the real Bluetooth LE server at launch
  bool game_controls = false;  // arrows = antenna lines, Z = tongue, X = tail (for game DLCs)
  std::string ble_adapter = ble::kDefaultAdapter;
  double audio_stretch = 3.0;
  std::string nand, spi_image, rom, pack;  // empty = defaults / command line
  bool w_ble = false, w_controls = false, w_settings = false, w_cpu = false, w_mem = false, w_io = false,
       w_state = false, w_keys = false, w_fun = false;
  std::map<std::string, std::string> keys;  // "key.<id>" -> combo, only bindings changed from the defaults
};

std::string settings_path() {
  std::string p;
  if (char* d = SDL_GetPrefPath("furbulator", "furbulator")) {
    p = d;
    SDL_free(d);
  }
  return p;
}

void load_settings(const std::string& file, Settings* s) {
  std::ifstream f(file);
  std::string line;
  while (std::getline(f, line)) {
    const auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
    auto b = [&](bool* x) { *x = v == "1"; };
    if (k == "scale") s->scale = std::max(1, std::min(8, std::atoi(v.c_str())));
    else if (k == "realtime") b(&s->realtime);
    else if (k == "muted") b(&s->muted);
    else if (k == "hle_boot") b(&s->hle_boot);
    else if (k == "full_view") b(&s->full_view);
    else if (k == "backlight_effect") b(&s->backlight_effect);
    else if (k == "status_bar") b(&s->status_bar);
    else if (k == "toolbar") b(&s->toolbar);
    else if (k == "log_ble_to_terminal") b(&s->log_ble_to_terminal);
    else if (k == "show_nrf_requests") b(&s->show_nrf_requests);
    else if (k == "show_sensor_stream") b(&s->show_sensor_stream);
    else if (k == "warn_glitch") b(&s->warn_glitch);
    else if (k == "ble_autostart") b(&s->ble_autostart);
    else if (k == "game_controls") b(&s->game_controls);
    else if (k == "ble_adapter") s->ble_adapter = v;
    else if (k == "detect_glitch") b(&s->detect_glitch);
    else if (k == "audio_stretch") s->audio_stretch = std::max(0.0, std::atof(v.c_str()));
    else if (k == "nand") s->nand = v;
    else if (k == "spi_image") s->spi_image = v;
    else if (k == "rom") s->rom = v;
    else if (k == "pack") s->pack = v;
    else if (k == "w_ble") b(&s->w_ble);
    else if (k == "w_controls") b(&s->w_controls);
    else if (k == "w_cpu") b(&s->w_cpu);
    else if (k == "w_mem") b(&s->w_mem);
    else if (k == "w_io") b(&s->w_io);
    else if (k == "w_state") b(&s->w_state);
    else if (k == "w_keys") b(&s->w_keys);
    else if (k == "w_fun") b(&s->w_fun);
    else if (k.rfind("key.", 0) == 0) s->keys[k] = v;  // resolved after SDL_Init (keys::Bindings::load)
  }
}

void save_settings(const std::string& file, const Settings& s) {
  std::ofstream f(file);
  f << "scale=" << s.scale << "\nrealtime=" << s.realtime << "\nmuted=" << s.muted << "\nhle_boot=" << s.hle_boot
    << "\nfull_view=" << s.full_view << "\nbacklight_effect=" << s.backlight_effect << "\nstatus_bar=" << s.status_bar << "\ntoolbar=" << s.toolbar
    << "\nlog_ble_to_terminal=" << s.log_ble_to_terminal << "\nshow_nrf_requests=" << s.show_nrf_requests
    << "\nshow_sensor_stream=" << s.show_sensor_stream << "\nwarn_glitch=" << s.warn_glitch
    << "\ndetect_glitch=" << s.detect_glitch << "\nble_autostart=" << s.ble_autostart
    << "\ngame_controls=" << s.game_controls
    << "\nble_adapter=" << s.ble_adapter << "\naudio_stretch=" << s.audio_stretch << "\nnand=" << s.nand
    << "\nspi_image=" << s.spi_image << "\nrom=" << s.rom << "\npack=" << s.pack << "\nw_ble=" << s.w_ble << "\nw_controls=" << s.w_controls
    << "\nw_cpu=" << s.w_cpu << "\nw_mem=" << s.w_mem << "\nw_io=" << s.w_io << "\nw_state=" << s.w_state << "\nw_keys=" << s.w_keys << "\nw_fun=" << s.w_fun << "\n";
  for (const auto& [k, v] : s.keys) f << k << "=" << v << "\n";
}

std::string hex_bytes(const std::vector<uint8_t>& b) {
  std::string s;
  char t[4];
  for (uint8_t x : b) {
    std::snprintf(t, sizeof t, "%s%02X", s.empty() ? "" : " ", x);
    s += t;
  }
  return s;
}

const char* mode_name(uint16_t m) {  // 0x53FC, names from what each mode was seen doing
  switch (m) {
    case 1: return "sleep";
    case 2: return "wake-up";
    case 3: return "awake";
    case 6: return "play";
    case 8: return "app (BLE)";
    case 10: return "sleep (mask)";
    case 0xFFFF: return "switching";
    default: return "?";
  }
}

const char* app_state_name(uint16_t s) {  // 0x4370, top-level main-loop state
  switch (s) {
    case 0: return "start-up";
    case 1: return "normal";
    case 6: return "production test A";
    case 7: return "production test B";
    case 8: return "production test C";
    case 9: return "production test D";
    default: return "?";
  }
}

struct BleLogEntry {
  double t;
  int kind;  // 0 = sent by us, 1 = GeneralPlusListen from the firmware, 2 = request to the nRF
  std::string text;
};

}  // namespace

int main(int argc, char** argv) {
  MachineConfig cfg;
  Settings set;
  const std::string pref = settings_path();
  const std::string settings_file = pref.empty() ? std::string() : pref + "settings.ini";
  for (int i = 1; i < argc; ++i) {  // answered without a window (and without loading the settings)
    const std::string a = argv[i];
    if (a == "--version") {
      std::printf("furbulator %s\n", FURBULATOR_VERSION);
      return 0;
    }
    if (a == "--help" || a == "-h") {
      usage();
      return 2;
    }
  }
  if (!settings_file.empty()) load_settings(settings_file, &set);
  bool use_mic = false;
  double quit_after = 0, reboot_at = -1, dlc_at = -1, force_at = -1, stabilise_at = -1;
  int fun_cli_eyes = 0, fun_cli_sound = 0, fun_cli_eyes_level = 4, fun_cli_sound_level = 4, fun_cli_harsh = 4;
  unsigned force_cli = 159;
  bool force_cli_direct = false, force_cli_visual = false;
  std::string dlc_cli;
  bool dlc_cli_fast = false, dlc_cli_inject = false;
  std::string shot, shot_prefix, gui_shot;
  double shot_every = 0;
  int cli_scale = 0;
  std::vector<std::pair<double, std::vector<uint8_t>>> gp_cmds;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--nand") cfg.nand_path = next();
    else if (a == "--pack") cfg.pack_path = next();
    else if (!a.empty() && a[0] != '-' && rompack::is_pack(a)) cfg.pack_path = a;  // "open with" a pack
    else if (a == "--spi") cfg.spi_path = next();
    else if (a == "--spi-from-image") cfg.spi_image = next();
    else if (a == "--rom") cfg.rom_path = next();
    else if (a == "--hle-boot") set.hle_boot = true;
    else if (a == "--mic") use_mic = true;  // live microphone -> ADC auto-sample input
    else if (a == "--mute") set.muted = true;
    else if (a == "--reboot-at") reboot_at = std::strtod(next().c_str(), nullptr);
    else if (a == "--audio-stretch") set.audio_stretch = std::max(0.0, std::strtod(next().c_str(), nullptr));
    else if (a == "--mic-wav") cfg.mic_wav = next();
    else if (a == "--sdram-cs") cfg.sdram_cs = std::strtol(next().c_str(), nullptr, 0);
    else if (a == "--cpi") cfg.cpi = std::strtol(next().c_str(), nullptr, 0);
    else if (a == "--video-hz") cfg.video_hz = std::strtod(next().c_str(), nullptr);
    else if (a == "--scale") cli_scale = std::max(1, int(std::strtol(next().c_str(), nullptr, 0)));
    else if (a == "--quit-after") quit_after = std::strtod(next().c_str(), nullptr);
    else if (a == "--shot") shot = next();
    else if (a == "--gui-shot") gui_shot = next();  // whole window incl. menus, saved at exit
    else if (a == "--ble-server") {  // real Bluetooth LE (Linux: on this adapter, e.g. hci0)
      if (i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1])) set.ble_adapter = next();
      set.ble_autostart = true;
    }
    else if (a == "--stabilise") stabilise_at = std::strtod(next().c_str(), nullptr);  // Fun -> Stabilise Firmware
    else if (a == "--fun-eyes" || a == "--fun-sound") {  // MODE[:LEVEL]: Fun -> eye / sound corruption
      const std::string v = next();
      const std::string mode = v.substr(0, v.find(':'));
      const int level = v.find(':') == std::string::npos ? 4 : std::atoi(v.c_str() + v.find(':') + 1);
      const size_t c2 = v.find(':', v.find(':') == std::string::npos ? v.size() : v.find(':') + 1);
      if (a == "--fun-sound" && c2 != std::string::npos) fun_cli_harsh = std::max(1, std::min(10, std::atoi(v.c_str() + c2 + 1)));
      static const char* const kEyes[] = {"off", "static", "tiles", "mixed"},
                              *const kSound[] = {"off", "crackle", "garble", "junk", "all"};
      int idx = -1;
      for (int k = 0; k < (a == "--fun-eyes" ? 4 : 5); ++k)
        if (mode == (a == "--fun-eyes" ? kEyes[k] : kSound[k])) idx = k;
      if (a == "--fun-sound" && mode == "both") idx = 4;  // the old name
      if (idx < 0) return usage();
      (a == "--fun-eyes" ? fun_cli_eyes : fun_cli_sound) = idx;
      (a == "--fun-eyes" ? fun_cli_eyes_level : fun_cli_sound_level) = std::max(1, std::min(10, level));
    }
    else if (a == "--force-glitch") {  // SECONDS:N[:direct], as furbyemu (Debug -> Force static glitch)
      const std::string v = next();
      const auto c = v.find(':');
      if (c == std::string::npos) return usage();
      force_at = std::strtod(v.c_str(), nullptr);
      force_cli = unsigned(std::atoi(v.c_str() + c + 1));
      force_cli_direct = v.find(":direct") != std::string::npos;
      force_cli_visual = v.find(":visual") != std::string::npos;
    }
    else if (a == "--dlc-upload" || a == "--dlc-inject") {  // SECONDS:FILE[:fast], as furbyemu
      const std::string v = next();
      const auto c = v.find(':');
      if (c == std::string::npos) return usage();
      dlc_at = std::strtod(v.substr(0, c).c_str(), nullptr);
      dlc_cli = v.substr(c + 1);
      dlc_cli_inject = a == "--dlc-inject";
      if (dlc_cli.size() > 5 && dlc_cli.compare(dlc_cli.size() - 5, 5, ":fast") == 0) {
        dlc_cli_fast = true;
        dlc_cli.resize(dlc_cli.size() - 5);
      }
    }
    else if (a == "--shot-every") {
      shot_every = std::strtod(next().c_str(), nullptr);
      shot_prefix = next();
    } else if (a == "--gp-cmd") {  // SECONDS:HEX, a GeneralPlusWrite (bluefluff format)
      const std::string kv = next();
      const auto c = kv.find(':');
      std::vector<uint8_t> bytes;
      if (c == std::string::npos || !ble::parse_hex_bytes(kv.substr(c + 1), &bytes) || bytes.size() > 29)
        return usage();
      gp_cmds.emplace_back(std::strtod(kv.substr(0, c).c_str(), nullptr), bytes);
    } else return usage();
  }
  if (cli_scale) set.scale = cli_scale;
  // Media: command line, then the saved settings (pack or files), then a furby-connect.fcrom next to
  // the executable or at the repo root, then the repo's dataset layout.
  auto no_media = [&] { return cfg.pack_path.empty() && cfg.nand_path.empty() && cfg.spi_path.empty() && cfg.spi_image.empty(); };
  if (no_media() && !set.pack.empty() && rompack::is_pack(set.pack)) cfg.pack_path = set.pack;
  if (no_media() && !set.nand.empty() && exists(set.nand) && exists(set.spi_image)) {
    cfg.nand_path = set.nand;
    cfg.spi_image = set.spi_image;
    if (cfg.rom_path.empty() && exists(set.rom)) cfg.rom_path = set.rom;
  }
  if (no_media()) {
    std::string exe_dir, root;
    if (char* base = SDL_GetBasePath()) {
      exe_dir = base;
      root = exe_dir + "../../";
      SDL_free(base);
    }
    // Release layout: roms/furby-connect.fcrom next to the executable, one level up (build/) or
    // two (build/Release/); the research repo keeps it at the root.
    for (const std::string& r : {exe_dir, exe_dir + "roms/", exe_dir + "../roms/", exe_dir + "../../roms/", root,
                                 std::string("roms/"), std::string()})
      if (cfg.pack_path.empty() && rompack::is_pack(r + "furby-connect.fcrom")) cfg.pack_path = r + "furby-connect.fcrom";
    for (const std::string& r : {root, std::string()}) {
      if (!cfg.pack_path.empty()) break;
      const std::string nand = r + "datasets/furbhax/firmware/extracted/NANDmainFLASH.BIN";
      const std::string img = r + "extracted/nand/fs/GameCode.bin";
      if (exists(nand) && exists(img)) {
        cfg.nand_path = nand;
        cfg.spi_image = img;
        const std::string rom = r + "extracted/rom/gpl162004a_rom_008000-017FFF.bin";
        if (cfg.rom_path.empty() && exists(rom)) cfg.rom_path = rom;  // enables speech decoding
        break;
      }
    }
    if (no_media()) {
      usage();
      return fail("No ROM pack or dumps given, and none found next to the executable.\n"
                  "Start it with a .fcrom file (furbyemu pack makes one) or --nand/--spi-from-image.");
    }
  }
  if (cfg.pack_path.empty() && (cfg.nand_path.empty() || (cfg.spi_path.empty() && cfg.spi_image.empty()))) return usage();
  if (!cfg.pack_path.empty()) std::printf("using ROM pack %s\n", cfg.pack_path.c_str());
  else
    std::printf("using %s and %s%s%s\n", cfg.nand_path.c_str(), cfg.spi_image.empty() ? cfg.spi_path.c_str() : cfg.spi_image.c_str(),
                cfg.rom_path.empty() ? "" : ", internal ROM ", cfg.rom_path.c_str());

  // Window first, so something appears at once even if booting fails.
  if (SDL_Init(SDL_INIT_VIDEO) != 0) return fail(std::string("SDL_Init failed: ") + SDL_GetError());
  const bool have_audio = SDL_InitSubSystem(SDL_INIT_AUDIO) == 0;
  if (!have_audio) std::printf("no audio: %s\n", SDL_GetError());
  std::printf("SDL video driver: %s\n", SDL_GetCurrentVideoDriver());
  constexpr int kMenuH = 27, kToolH = 40, kStatusH = 30;  // initial guesses; the real heights come from ImGui
  auto view_size = [&](int* w, int* h) {
    if (set.full_view) {
      *w = 320 * set.scale / 2;
      *h = 240 * set.scale / 2;
    } else {
      *w = int(kEyesW) * set.scale;
      *h = int(kEye) * set.scale;
    }
    *h += kMenuH + (set.toolbar ? kToolH : 0) + (set.status_bar ? kStatusH : 0);
  };
  int ww0, wh0;
  view_size(&ww0, &wh0);
  SDL_Window* win = SDL_CreateWindow("furbulator", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, ww0, wh0,
                                     SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
  if (!win) return fail(std::string("SDL_CreateWindow failed: ") + SDL_GetError());
  SDL_RaiseWindow(win);
  // No vsync: presenting must not block, or it eats into the emulation budget of each frame.
  SDL_Renderer* ren = SDL_CreateRenderer(win, -1, 0);
  if (!ren) return fail(std::string("SDL_CreateRenderer failed: ") + SDL_GetError());
  SDL_SetRenderDrawColor(ren, 22, 24, 29, 255);
  SDL_RenderClear(ren);
  SDL_RenderPresent(ren);
  auto resize_window = [&] {
    int w, h;
    view_size(&w, &h);
    SDL_SetWindowSize(win, w, h);
  };

#ifdef _WIN32
  // The .exe is a GUI program: started from Explorer it has nowhere to print (the Bluetooth server's log,
  // the GeneralPlusWrite traffic). Windows has no terminal to lend the output to, so give it a window of
  // its own: a console cannot be added to a GUI process afterwards, so this process starts a copy of
  // itself in a new console and leaves; the copy finds it attached and goes on.
  if (!GetConsoleWindow() && !std::getenv("FURBULATOR_CONSOLE")) {  // not one of its own
    wchar_t cmd[MAX_PATH * 8];  // cmd.exe passes it on to the program's own command line
    std::swprintf(cmd, MAX_PATH * 8, L"cmd.exe /c \"\"%ls\" > CONOUT$ 2>&1\"", GetCommandLineW());
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
      CloseHandle(pi.hThread);
      // The console belongs to the copy and goes when it does: wait for it to be up (the other process
      // starts SDL within a second or two) so that this one's exit cannot close it underneath.
      WaitForInputIdle(pi.hProcess, 5000);
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      CloseHandle(pi.hProcess);
      return 0;
    }
  }
#endif

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  const std::string imgui_ini = pref.empty() ? std::string() : pref + "imgui.ini";
  io.IniFilename = imgui_ini.empty() ? nullptr : imgui_ini.c_str();
  ui::setup(io);
  ImGui_ImplSDL2_InitForSDLRenderer(win, ren);
  ImGui_ImplSDLRenderer2_Init(ren);

  FurbyMachine m(cfg);
  std::string err;
  if (!m.setup(&err)) return fail(err);

  // ---- Bluetooth: log of what we send and what the firmware sends back ----
  std::deque<BleLogEntry> ble_log;
  bool ble_log_scroll = false;
  auto log_ble = [&](int kind, const std::string& text) {
    ble_log.push_back({m.seconds(), kind, text});
    while (ble_log.size() > 3000) ble_log.pop_front();
    ble_log_scroll = true;
  };
  std::map<std::vector<uint8_t>, uint64_t> nrf_requests;
  ble::DlcUploader dlc;
  ble::DlcInjector inj;  // automatic: survey, make room, upload, check, load, activate
  ble::DlcInjector::Options inj_opt;
  inj.on_log = [&](const std::string& s) { log_ble(1, "inject: " + s); };
  int dlc_slot = 0;        // the DLC panel's Slot field
  int dlc_pick = 0;        // finding the upload's slot: 1 waiting for 72 before, 2 uploading, 3 waiting for 72 after
  uint32_t dlc_pre_filled = 0;
  std::string dlc_slot_note;
  ble::GattServer gatt;  // real Bluetooth LE (BlueZ, the Windows Runtime or CoreBluetooth); Tools or --ble-server
  ble::NordicBridge bridge;
  unsigned file_acks = 0;
  std::string gatt_err;
  std::mutex gatt_value_mu;  // the server's characteristics as last notified (a Read gets those)
  std::vector<uint8_t> gatt_last[size_t(ble::GattServer::Char::FileWrite) + 1];
  gatt.on_read = [&](ble::GattServer::Char c, std::vector<uint8_t>* value) {
    std::lock_guard<std::mutex> lk(gatt_value_mu);
    if (size_t(c) < sizeof gatt_last / sizeof gatt_last[0]) *value = gatt_last[size_t(c)];
  };
  uint32_t slots_filled = 0, slots_active = 0;
  bool slots_known = false;
  auto on_gp = [&](const std::vector<uint8_t>& p) {
    if (p.size() >= 3 && p[1] == 0x00) {
      const std::vector<uint8_t> d(p.begin() + 2, p.end());
      dlc.on_listen(d, m.seconds());
      inj.on_listen(d, m.seconds());
      {
        std::lock_guard<std::mutex> lk(gatt_value_mu);
        gatt_last[size_t(ble::GattServer::Char::GeneralPlusListen)] = d;
      }
      gatt.notify(ble::GattServer::Char::GeneralPlusListen, d);  // to a connected app
      if (d.size() >= 9 && d[0] == 0x72) {  // SlotsInfo: filled bits in bytes 3-4, active in 7-8 (furble.js)
        slots_filled = uint32_t(d[3]) << 8 | d[4];
        slots_active = uint32_t(d[7]) << 8 | d[8];
        slots_known = true;
        if (dlc_pick == 1) {  // slot table before the upload
          dlc_pre_filled = slots_filled;
          dlc_pick = 2;
        } else if (dlc_pick == 3) {  // after: the slot that became filled is where the DLC went
          const uint32_t added = slots_filled & ~dlc_pre_filled;
          dlc_pick = 0;
          for (int i = 0; i < 16; ++i)
            if (added & (1u << i)) {
              dlc_slot = i;
              dlc_slot_note = "stored in slot " + std::to_string(i) + ": Load (60), then Activate (61)";
              break;
            }
          if (!added) dlc_slot_note = "no new slot appeared (an existing slot was reused?): check Slots info";
          log_ble(1, "DLC " + dlc_slot_note);
        }
      }
    }
    const bool request = p.size() >= 2 && p[1] != 0x00;
    if (request && nrf_requests[p]++ && !(p.size() == 2 && p[1] == 0x0D)) return;  // each request once
    const bool stream = !request && p.size() >= 3 && p[2] == 0x21;
    const std::string text = ble::format_gp_link_packet(p);
    if (!stream || set.show_sensor_stream) log_ble(request ? 2 : 1, text);
    if (set.log_ble_to_terminal && !stream) {
      std::printf("t=%.2fs %s\n", m.seconds(), text.c_str());
      std::fflush(stdout);
    }
  };
  m.nrf.on_gp_packet = on_gp;
  struct ConsoleCmd { std::vector<uint8_t> bytes; bool raw; };
  std::mutex console_mu;
  std::vector<ConsoleCmd> console_q;
  std::thread([&console_mu, &console_q] {  // terminal console (hex + Enter)
    std::string line;
    while (std::getline(std::cin, line)) {
      bool raw = false;
      size_t p = line.find_first_not_of(" \t");
      if (p == std::string::npos) continue;
      if (line.compare(p, 3, "raw") == 0) {
        raw = true;
        p += 3;
      }
      std::vector<uint8_t> b;
      if (!ble::parse_hex_bytes(line.substr(p), &b) || (!raw && b.size() > 29)) {
        std::printf("console: expected hex bytes (max 29), e.g. \"14 ff 00 00\" or \"raw 07 00 00 14 ff 00 00\"\n");
        continue;
      }
      std::lock_guard<std::mutex> lk(console_mu);
      console_q.push_back({b, raw});
    }
  }).detach();
  auto send_ble = [&](const std::vector<uint8_t>& b, bool raw) {
    if (!raw && set.warn_glitch && ble::is_static_glitch_command(b) && m.sg_guard().present)
      std::printf("note: %s would trigger the static glitch; this ROM has the static glitch guard, which corrects it\n",
                  hex_bytes(b).c_str());
    else if (!raw && set.warn_glitch && ble::is_static_glitch_command(b))
      std::printf("WARNING: %s triggers the static glitch (name specific %u > 128): the firmware plays a wrong clip\n"
                  "         and loops on a junk sequence pointer until a reboot; eyes/sound may corrupt and the toy\n"
                  "         may crash (131). Sending anyway (the terminal / --gp-cmd don't ask).\n",
                  hex_bytes(b).c_str(), unsigned(b[5]));
    const std::string name = raw ? "" : ble::describe_gp_write(b);
    const std::string text = std::string(raw ? "nRF->GP records: " : "GeneralPlusWrite: ") + hex_bytes(b) +
                             (name.empty() ? "" : " (" + name + ")");
    log_ble(0, text);
    if (set.log_ble_to_terminal) std::printf("t=%.2fs %s\n", m.seconds(), text.c_str());
    if (raw) m.nrf.queue_records(b);
    else m.nrf.queue_app_write(b);
    m.sync();
  };

  std::string dlc_msg;
  bool dlc_fast = true;  // the app's ~4 kB/s pace makes a Connect World DLC take minutes
  std::string inj_msg;
  auto start_inject_bytes = [&](std::vector<uint8_t> d, const std::string& name12, const std::string& what) {
    inj_msg.clear();
    if (m.powered_off()) return void(inj_msg = "the Furby is off: wake it first");
    if (inj.busy() || dlc.state() == ble::DlcUploader::State::Sending) return void(inj_msg = "a transfer is running");
    inj_opt.check_staged = m.staged_firmware_check();  // the emulator can see the NAND: check the load
    if (!inj.start(m.nrf, std::move(d), name12, inj_opt, m.seconds())) return void(inj_msg = inj.status());
    m.sync();
    log_ble(0, "DLC injection started: " + what);
  };
  auto start_inject = [&](const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    if (d.empty()) return void(inj_msg = "cannot read " + path);
    start_inject_bytes(std::move(d), dlcedit::upload_name(path), path);
  };
  auto start_dlc = [&](const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), {});
    std::string base = path.substr(path.find_last_of("/\\") + 1);
    for (auto& ch : base) ch = char(std::toupper(static_cast<unsigned char>(ch)));
    if (d.empty()) {
      dlc_msg = "cannot read " + path;
      return;
    }
    m.nrf.queue_app_write({0x72});  // slot table before, to find where the DLC lands
    dlc_pick = 1;
    dlc_slot_note.clear();
    if (!dlc.start(m.nrf, d, base.substr(0, 12), 0x02, dlc_fast, m.seconds())) {
      dlc_pick = 0;
      dlc_msg = "cannot start the upload";
      return;
    }
    m.sync();
    log_ble(0, "DLC upload: " + path + " (" + std::to_string(d.size()) + " bytes) as " + base.substr(0, 12));
    dlc_msg.clear();
  };
  auto start_gatt = [&] {
    gatt_err.clear();
    if (!gatt.start(set.ble_adapter, "Furby", &gatt_err)) {
      log_ble(3, "Bluetooth LE server: " + gatt_err);
      return;
    }
    log_ble(0, "Bluetooth LE server: " + gatt.status());
  };
  auto service_gatt = [&] {  // client writes -> link / nRF bridge (emulator thread)
    for (const auto& ev : gatt.drain()) {
      using C = ble::GattServer::Char;
      if (ev.kind != ble::GattServer::Event::Write) {
        log_ble(2, std::string("BLE app ") + (ev.kind == ble::GattServer::Event::Subscribed ? "subscribed to " : "unsubscribed from ") +
                       ble::char_name(ev.ch));
        continue;
      }
      if (ev.ch == C::GeneralPlusWrite) {
        if (ev.data.empty() || ev.data.size() > 29) continue;
        const std::string nm = ble::describe_gp_write(ev.data);
        log_ble(0, "BLE app GeneralPlusWrite: " + hex_bytes(ev.data) + (nm.empty() ? "" : " (" + nm + ")"));
        m.nrf.queue_app_write(ev.data);
      } else if (ev.ch == C::NordicWrite) {
        const auto reply = bridge.nordic_write(ev.data);
        log_ble(0, "BLE app NordicWrite: " + hex_bytes(ev.data));
        if (!reply.empty()) {
          {
            std::lock_guard<std::mutex> lk(gatt_value_mu);
            gatt_last[size_t(C::NordicListen)] = reply;
          }
          gatt.notify(C::NordicListen, reply);
        }
      } else if (ev.ch == C::FileWrite) {
        if (!ev.data.empty() && ev.data.size() <= 29) m.nrf.queue_file_data(ev.data.data(), ev.data.size());  // DLC
        if (bridge.packet_acks_enabled() && ++file_acks == 2) {  // "09 02" every two packets (inferred cadence)
          gatt.notify(C::NordicListen, {0x09, 0x02});
          file_acks = 0;
        }
      }
    }
    m.sync();
  };
  if (m.spi_synth_bytes) std::printf("SPI NOR synthesized from %s - assumption, not a dump\n", cfg.spi_image.c_str());
  auto do_boot = [&]() -> bool {
    if (m.soc.internal_rom_mapped() && !set.hle_boot) {
      m.boot_real();  // real boot: the internal ROM runs from its reset vector (0xF000)
      std::printf("booting through the internal ROM (reset vector %04X): %s\n", m.soc.bus().read(0xFFF7),
                  m.boot_image_note.c_str());
      return true;
    }
    const auto rep = m.boot();
    std::printf("HLE boot: %s\n", m.boot_image_note.c_str());
    if (rep.outcome == BootRomHle::Outcome::Booted) return true;
    for (const auto& l : rep.log) std::printf("  rom: %s\n", l.c_str());
    return false;
  };
  if (!do_boot()) return fail("The boot ROM did not start user code (see the terminal for its log).");

  // ---- sound ----
  SDL_AudioDeviceID out_dev = 0;
  int out_rate = 0;
  auto open_out = [&](int rate) {
    if (!have_audio) return;
    if (out_dev) SDL_CloseAudioDevice(out_dev);
    SDL_AudioSpec want{}, have{};
    want.freq = rate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 512;
    out_dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    out_rate = rate;
    if (!out_dev) std::printf("cannot open audio output: %s\n", SDL_GetError());
    else SDL_PauseAudioDevice(out_dev, set.muted ? 1 : 0);
  };
  m.dac.capture = true;
  SDL_AudioDeviceID in_dev = 0;
  std::deque<int16_t> mic_q;
  bool noise = false;
  auto open_mic = [&](bool on) {
    if (in_dev) {
      SDL_CloseAudioDevice(in_dev);
      in_dev = 0;
    }
    mic_q.clear();
    if (!on || !have_audio) return;
    SDL_AudioSpec want{}, have{};
    want.freq = 20000;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 512;
    in_dev = SDL_OpenAudioDevice(nullptr, 1, &want, &have, 0);
    if (!in_dev) std::printf("cannot open microphone: %s\n", SDL_GetError());
    else SDL_PauseAudioDevice(in_dev, 0);
  };
  open_mic(use_mic);
  std::vector<int16_t> resampled;  // dynamic rate control state
  double rs_pos = 0, rs_ratio_sum = 0, rs_ratio = 1.0, rs_queue_avg = 0.10;
  int16_t rs_last_l = 0, rs_last_r = 0;
  uint64_t rs_ratio_n = 0, rs_dropped = 0;
  std::mt19937 rng(1);
  auto live_mic = [&]() -> uint16_t {
    if (noise) return uint16_t(int16_t(std::uniform_int_distribution<int>(-20000, 20000)(rng)) ^ 0x8000);
    if (mic_q.empty()) return 0x8000;  // silence
    const int16_t v = mic_q.front();
    mic_q.pop_front();
    return uint16_t(v ^ 0x8000);
  };
  const bool use_live_mic = cfg.mic_wav.empty();
  if (use_live_mic) m.adc.mic = live_mic;

  // ---- inputs ----
  // Orientation presets (gravity in g; names as the firmware's debug page prints them).
  struct Orient { const char* name; double x, y, z; };
  static const Orient kOrient[] = {{"Upright", 0, -1, 0},       {"Upside down", 0, 1, 0},
                                   {"Lying on left", 1, 0, 0},  {"Lying on right", -1, 0, 0},
                                   {"Lying on back", 0, 0, 1},  {"Lying on face", 0, 0, -1}};
  int orient = 0;
  bool shake = false;
  int tilt_x = 0, tilt_z = 0;  // -1/0/+1 while arrow keys are held
  std::mt19937 shake_rng(7);
  std::uniform_real_distribution<double> shake_d(-2.0, 2.0);
  auto update_accel = [&] {
    const Orient& o = kOrient[orient];
    double x = o.x, y = o.y, z = o.z;
    if (tilt_x || tilt_z) {  // ~45 degrees from the chosen orientation's "up" axis
      const double c = 0.7071;
      x = x * c + tilt_x * c;
      y = y * c;
      z = z * c + tilt_z * c;
    }
    if (shake) {
      x += shake_d(shake_rng);
      y += shake_d(shake_rng);
      z += shake_d(shake_rng);
    }
    m.accel.set_g(x, y, z);
  };
  // Sensor lines: {port, mask, active level}. IOA inputs are active low, IOB14 active high.
  struct Sensor { const char* name; unsigned port; uint16_t mask; bool level; };
  static const Sensor kSensor[7] = {{"Antenna 1", 0, 0x0100, false}, {"Antenna 2", 0, 0x0200, false},
                                    {"Antenna 3", 0, 0x0400, false}, {"Antenna 4", 0, 0x0800, false},
                                    {"Tongue", 0, 0x1000, false},    {"Tail", 0, 0x2000, false},
                                    {"Test contact", 1, 0x4000, true}};
  bool sensor_key[7] = {}, sensor_gui[7] = {}, sensor_now[7] = {};
  auto apply_sensors = [&] {
    for (int i = 0; i < 7; ++i) {
      const bool on = sensor_key[i] || sensor_gui[i];
      if (on == sensor_now[i]) continue;
      sensor_now[i] = on;
      const Sensor& s = kSensor[i];
      if (on) m.gpio.drive_input(s.port, s.mask, s.level ? s.mask : 0);
      else m.gpio.release_input(s.port, s.mask);
      m.sync();
    }
  };
  // Capacitive pads on the daughterboard (Daughterboard::caps): keys 8 9 0 -, Controls buttons.
  static const char* const kCapName[4] = {"Head", "Tummy", "Left side", "Right side"};
  bool cap_key[4] = {}, cap_gui[4] = {};
  auto apply_caps = [&] {
    uint8_t c = 0;
    for (int i = 0; i < 4; ++i)
      if (cap_key[i] || cap_gui[i]) c |= uint8_t(1u << i);
    m.daughter.caps = c;
  };
  // Keyboard: rebindable actions (keybinds.h, Settings -> Keys). held[] = hold actions whose key is down;
  // down_keys remembers which action each pressed key started, so its release ends the same action even
  // if the bindings or the modifiers changed in between.
  keys::Bindings kb;
  for (const auto& bad : kb.load(set.keys)) std::printf("settings: ignored key binding %s\n", bad.c_str());
  bool held[size_t(keys::Act::Count)] = {};
  std::map<SDL_Keycode, keys::Act> down_keys;
  int capture = -1;  // Settings -> Keys: the action waiting for its new key
  std::string capture_note;
  auto kbl = [&](keys::Act a) {  // menu shortcut text for an action
    static std::string cache[size_t(keys::Act::Count)];
    cache[size_t(a)] = kb.label(a);
    return cache[size_t(a)].c_str();
  };
  auto apply_held = [&] {  // hold actions -> sensor lines, pads, tilt
    using keys::Act;
    auto h = [&](Act a) { return held[size_t(a)]; };
    const bool g = set.game_controls;
    sensor_key[0] = h(Act::Antenna1) || (g && h(Act::GameAntenna1));
    sensor_key[1] = h(Act::Antenna2) || (g && h(Act::GameAntenna2));
    sensor_key[2] = h(Act::Antenna3) || (g && h(Act::GameAntenna3));
    sensor_key[3] = h(Act::Antenna4) || (g && h(Act::GameAntenna4));
    sensor_key[4] = h(Act::Tongue) || (g && h(Act::GameTongue));
    sensor_key[5] = h(Act::Tail) || (g && h(Act::GameTail));
    sensor_key[6] = h(Act::Contact);
    cap_key[0] = h(Act::TouchHead);
    cap_key[1] = h(Act::TouchTummy);
    cap_key[2] = h(Act::TouchLeft);
    cap_key[3] = h(Act::TouchRight);
    tilt_x = int(h(Act::TiltRight)) - int(h(Act::TiltLeft));
    tilt_z = int(h(Act::TiltForward)) - int(h(Act::TiltBack));
  };
  auto set_game_controls = [&](bool on) {
    set.game_controls = on;
    for (auto& x : held) x = false;  // nothing stays held across the switch
    down_keys.clear();
    for (int i = 0; i < 6; ++i) sensor_key[i] = false;
    tilt_x = tilt_z = 0;
  };
  struct SchedInput { double t; unsigned port; uint16_t mask; int level; };
  std::vector<SchedInput> sched;
  int mask = -1;  // fitted sleep-mask entry, kept across reboots
  auto fit_mask = [&](int entry) {
    mask = entry;
    m.set_sleep_mask(entry);
    std::printf("t=%.2fs sleep mask: %s\n", m.seconds(), FurbyMachine::sleep_mask_name(m.sleep_mask()));
  };

  // ---- run state ----
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  bool running = true, paused = false, trapped = false;
  double wall_emulated = 0;
  double speed = 0, speed_emu = 0, speed_wall = 0;
  auto speed_at = clock::now();
  auto frame_start = clock::now();
  std::vector<uint32_t> px, img;
  unsigned img_w = 0, img_h = 0;
  SDL_Texture* tex = nullptr;
  unsigned tex_w = 0, tex_h = 0;
  double render_s = 0, emu_s = 0;
  uint64_t renders = 0;
  double next_shot = shot_every;
  std::set<uint32_t> breakpoints;
  std::string status_msg;
  double status_msg_until = 0;
  auto note = [&](const std::string& s) {
    status_msg = s;
    status_msg_until = std::chrono::duration<double>(clock::now() - t0).count() + 4;
    std::printf("%s\n", s.c_str());
  };

  // Reboot: rebuild the machine in place (every chip back to its power-on state; references to
  // `m` held by the callbacks stay valid), optionally keeping the NAND contents.
  size_t resets_seen = 0;  // chip resets (watchdog) already reported
  // Live static-glitch monitor (machine.h StaticGlitchMonitor): the furthest stage seen so far is
  // glitch_stage; a reboot starts over.
  StaticGlitchMonitor glitch_mon;
  GlitchReport glitch_rep;
  int glitch_stage = GlitchReport::None;
  double glitch_at = 0;
  bool glitch_writes_warned = false;
  fun::FunGlitch fun;                                     // Fun -> eye / sound corruption (toy keeps working)
  int nand_target = 0, nand_len_log2 = 12;                // Fun -> NAND corrupter: target kind, 2^n bytes
  int fw_region = 2, fw_len_log2 = 4;                     // Fun -> firmware corrupter: region, 2^n bytes
  fun.visual_mode = fun_cli_eyes;
  fun.audio_mode = fun_cli_sound;
  fun.visual_level = fun_cli_eyes_level;
  fun.audio_level = fun_cli_sound_level;
  fun.junk_harshness = fun_cli_harsh;
  // Periodic checks in emulated seconds; the clock restarts at 0 on every reboot, so reboot() resets them
  // (otherwise the live monitor stays silent until the new clock passes the old time, and never arms).
  double guard_next = 0, glitch_next = 0;  // static glitch guard ROM / live monitor: next poll
  double vis_next_report = 0;              // no-visual-glitch ROM: next report allowed
  auto reboot = [&](bool keep_nand) {
    resets_seen = 0;
    guard_next = glitch_next = vis_next_report = 0;
    fun.reindex();  // the NAND may be another pack's
    if (!keep_nand) fun.forget_nand_edits();  // a fresh NAND has none of them
    fun.forget_firmware_edits();               // the firmware image is reloaded
    glitch_mon.reset();
    glitch_rep = GlitchReport();
    glitch_stage = GlitchReport::None;
    glitch_writes_warned = false;
    inj.cancel("the Furby was rebooted");
    std::vector<uint8_t> nand;
    if (keep_nand) nand.assign(m.nand.image(), m.nand.image() + NandTc58bvg0s3::kImageSize);
    m.~FurbyMachine();
    new (&m) FurbyMachine(cfg);
    std::string e2;
    if (!m.setup(&e2)) {
      note("reboot failed: " + e2);
      trapped = true;
      return;
    }
    if (keep_nand) std::copy(nand.begin(), nand.end(), m.nand.image());
    nrf_requests.clear();
    m.nrf.on_gp_packet = on_gp;
    m.dac.capture = true;
    if (use_live_mic) m.adc.mic = live_mic;
    if (mask >= 0) m.set_sleep_mask(mask);
    for (bool& s : sensor_now) s = false;
    if (!do_boot()) {
      note("reboot: the boot ROM did not start user code");
      trapped = true;
      return;
    }
    trapped = false;
    wall_emulated = 0;
    rs_pos = 0;
    if (out_dev) SDL_ClearQueuedAudio(out_dev);
    note(keep_nand ? "rebooted (NAND contents kept)" : "rebooted (NAND reloaded from the image)");
  };
  // Switch to a ROM pack (File menu, drag and drop, Settings): the pack replaces all media.
  auto load_pack = [&](const std::string& path) {
    std::string e2;
    std::vector<rompack::SectionInfo> t;
    uint16_t ver;
    if (!rompack::read_table(path, &t, &ver, &e2)) {
      note(e2);
      return;
    }
    cfg.pack_path = path;
    cfg.nand_path.clear();
    cfg.spi_path.clear();
    cfg.spi_image.clear();
    cfg.rom_path.clear();
    set.pack = path;
    reboot(false);
    note("loaded ROM pack " + path);
  };
  auto test_mode = [&](bool select) {  // production test: contact (IOB14) touched at power-on
    reboot(true);
    m.gpio.drive_input(1, 0x4000, 0x4000);
    sched.clear();
    sched.push_back({1.0, 1, 0x4000, -1});
    if (!select) {  // touch again inside the selection window -> mode A
      sched.push_back({1.5, 1, 0x4000, 1});
      sched.push_back({2.0, 1, 0x4000, -1});
    }
    note(select ? "production test: selection window open ~0.5-3 s (7 = A, 6 = B, 5 = C, 1-4 = D)"
                : "production test: entering mode A (TM A01); 7 = next test");
  };
  auto save_screenshot = [&] {
    char nm[64];
    std::snprintf(nm, sizeof nm, "furbulator_%07.2fs.ppm", m.seconds());
    if (!img.empty() && GplSpriteRenderer::write_ppm(nm, img, img_w, img_h)) note(std::string("screenshot -> ") + nm);
  };
  auto set_muted = [&](bool mu) {
    set.muted = mu;
    if (out_dev) SDL_PauseAudioDevice(out_dev, mu ? 1 : 0);
  };
  auto wake = [&] {
    note("power on (wake input; the real wake source is not known)");
    reboot(true);
  };

  // ---- static glitch: confirmation before sending, outcome check after ----
  std::vector<uint8_t> pending_glitch;  // command waiting for confirmation
  bool open_glitch_confirm = false, show_glitch_notice = false;

  StaticGlitchForcer forcer;                              // Debug -> Force static glitch
  StaticGlitchStabiliser stabiliser;                      // Fun -> Stabilise Firmware (no reboot)
  auto stabilise = [&] {
    forcer.cancel("cancelled: the firmware is being stabilised");
    stabiliser.start(m, glitch_mon);
    log_ble(stabiliser.state() == StaticGlitchStabiliser::State::Failed ? 3 : 2, "Stabilise: " + stabiliser.status());
    if (!stabiliser.busy()) note("Stabilise: " + stabiliser.status());
  };
  bool force_direct = false;

  // ---- Fun: shared by the Fun menu and the Fun panel ----
  struct FunLogEntry {
    double t;
    int level;  // 2 info, 3 problem
    std::string text;
  };
  std::deque<FunLogEntry> fun_log;  // newest first, shown in the Fun panel
  auto fun_report = [&](const char* what, int level, const std::string& r) {
    note(std::string(what) + ": " + r);
    log_ble(level, std::string(what) + ": " + r);
    fun_log.push_front({m.seconds(), level, std::string(what) + ": " + r});
    if (fun_log.size() > 40) fun_log.pop_back();
  };
  auto size_label = [](size_t n) {
    char b[32];
    if (n >= 1048576) std::snprintf(b, sizeof b, "%zu MB", n >> 20);
    else if (n >= 1024) std::snprintf(b, sizeof b, "%zu KB", n >> 10);
    else std::snprintf(b, sizeof b, "%zu byte%s", n, n == 1 ? "" : "s");
    return std::string(b);
  };
  static const char* const kFunNandTarget[] = {"Any File", "Eye Art (.CEL)", "Audio (.AMF)"};
  static const char* const kFunFwRegion[] = {"Anywhere", "Code (functions)", "Data (tables, strings, scripts)"};
  auto fun_corrupt_nand = [&] {
    fun_report("NAND corrupter", 2, fun.corrupt_nand(m, size_t(1) << nand_len_log2, nand_target));
  };
  auto fun_undo_nand = [&] { fun_report("NAND corrupter", 2, fun.undo_nand(m)); };
  auto fun_corrupt_fw = [&] {
    fun_report("Firmware corrupter", 3, fun.corrupt_firmware(m, size_t(1) << fw_len_log2, fw_region));
  };
  auto fun_undo_fw = [&] { fun_report("Firmware corrupter", 2, fun.undo_firmware(m)); };
  auto fun_force = [&](unsigned name, bool direct, bool visual) {
    forcer.start(m, name, direct, visual);
    const bool failed = forcer.state() == StaticGlitchForcer::State::Failed;
    if (forcer.busy()) log_ble(2, "Force static glitch: " + forcer.status());
    else fun_report("Force static glitch", failed ? 3 : 2, forcer.status());
  };
  auto fun_active = [&] { return fun.visual_mode != fun::FunGlitch::Off || fun.audio_mode != fun::FunGlitch::AudioOff; };
  auto fun_stop_all = [&] {
    fun.visual_mode = fun::FunGlitch::Off;
    fun.audio_mode = fun::FunGlitch::AudioOff;
    fun_report("Fun", 2, "eye and sound corruption off");
  };
  static const char* const kFunVisShort[] = {"Off", "Static", "Tiles", "Mixed"};
  static const char* const kFunVisLong[] = {"Off", "Static (audio data as pixels)", "Scrambled Tiles (other art)",
                                            "Mixed (like the real glitch)"};
  static const char* const kFunVisHelp[] = {
      "",
      "Audio data drawn as pixels.",
      "Pieces of other eye art.",
      "Static and tiles.",
  };
  static const char* const kFunAudShort[] = {"Off", "Crackle", "Garble", "Junk", "All"};
  static const char* const kFunAudLong[] = {"Off", "Crackle and Static", "Garble (stutter, bit-crush, dropouts)",
                                            "Junk Decode (the real glitch's sound)", "All"};
  static const char* const kFunAudHelp[] = {
      "",
      "Clicks and bursts of static.",
      "Stutter, bit flips and bit-crush.",
      "Speech decoded with flipped bits, or flash data played as audio.",
      "Crackle, Garble and Junk together.",
  };
  unsigned vis_fixes_seen = 0;  // no-visual-glitch mod ROM corrections already reported
  unsigned guard_fixes_seen = 0, guard_error_seen = 0;
  auto request_send = [&](const std::vector<uint8_t>& b, bool raw) {  // GUI senders
    if (!raw && set.warn_glitch && ble::is_static_glitch_command(b) && !m.sg_guard().present) {
      pending_glitch = b;
      open_glitch_confirm = true;
      return;
    }
    send_ble(b, raw);
  };

  // ---- debug tool state ----
  char pack_input[512] = "";
  bool open_pack_popup = false, open_about = false, open_keys_tab = false;
  char ble_input[256] = "";
  char dlc_path[512] = "";
  // DLC builder (Bluetooth console -> DLC -> Build): base DLC or firmware, one edit per line
  char build_base[512] = "", build_out[512] = "";
  char build_edits[4096] = "";
  int build_src = 0;  // 0 = a base .dlc, 1 = firmware from the loaded ROM pack, 2 = firmware from a file
  std::vector<std::string> build_log;
  bool build_ok = false;
  if (!pref.empty()) std::snprintf(build_out, sizeof build_out, "%scustom.dlc", pref.c_str());
  bool ble_raw = false;
  float antenna_rgb[3] = {1, 0, 0};
  int act[4] = {0x21, 0, 0, 0};  // trigger action: input, index, subindex, specific
  int mem_region = 0;
  uint32_t mem_goto = 0;
  bool mem_goto_pending = false;
  int mem_edit = -1;  // index being edited
  char mem_edit_buf[16] = "";
  bool io_writes = false;
  char io_filter[32] = "";
  bool io_named_only = true;
  char bp_input[16] = "";

  auto io_value = [&](uint16_t a) { return m.soc.io().peek(a); };
  std::vector<uint16_t> io_named;  // addresses with a known name (built once)
  for (uint32_t a = 0x7000; a < 0x8000; ++a)
    if (gpl_reg_info(uint16_t(a))) io_named.push_back(uint16_t(a));
  auto ram = [&](uint16_t a) { return m.soc.sram().words()[a]; };

  if (set.ble_autostart && ble::GattServer::available()) start_gatt();

  // ---- main loop ----
  while (running) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      ImGui_ImplSDL2_ProcessEvent(&e);
      if (e.type == SDL_QUIT) running = false;
      if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_CLOSE) running = false;
      if (e.type == SDL_DROPFILE) {  // drag and drop a .fcrom onto the window
        const std::string f = e.drop.file;
        SDL_free(e.drop.file);
        if (rompack::is_pack(f)) {
          load_pack(f);
        } else if (f.size() > 4 && (f.substr(f.size() - 4) == ".dlc" || f.substr(f.size() - 4) == ".DLC")) {
          start_inject(f);  // drop a DLC: inject it (survey, make room, upload, load, activate)
          set.w_ble = true;
        } else {
          note("not a Furby ROM pack or DLC: " + f);
        }
      }
      // Settings -> Keys: the next key press becomes the binding (Esc cancels, Backspace unbinds).
      if (capture >= 0 && e.type == SDL_KEYDOWN && !e.key.repeat) {
        const SDL_Keycode k = e.key.keysym.sym;
        if (keys::is_modifier(k)) continue;
        const keys::Act a = keys::Act(capture);
        capture = -1;
        if (k == SDLK_ESCAPE) continue;
        keys::Combo c;
        if (k != SDLK_BACKSPACE && k != SDLK_DELETE) c = {k, keys::mods_of(e.key.keysym.mod)};
        capture_note.clear();
        for (keys::Act o : kb.conflicts(a, c)) {
          kb.set(o, {});
          capture_note += std::string(capture_note.empty() ? "" : ", ") + keys::info(o).label;
        }
        if (!capture_note.empty()) capture_note = keys::to_string(c) + " was taken: unbound " + capture_note;
        kb.set(a, c);
        continue;
      }
      const bool typing = io.WantTextInput;
      if (e.type == SDL_KEYUP) {  // releases always end what their press started, even while typing
        const auto it = down_keys.find(e.key.keysym.sym);
        if (it != down_keys.end()) {
          held[size_t(it->second)] = false;
          if (it->second == keys::Act::Shake) shake = false;
          if (it->second == keys::Act::Noise) noise = false;
          down_keys.erase(it);
        }
      }
      if (e.type == SDL_KEYDOWN && !e.key.repeat && !typing) {
        using keys::Act;
        Act act;
        if (!kb.find(e.key.keysym.sym, keys::mods_of(e.key.keysym.mod), set.game_controls, &act)) continue;
        const keys::Info& in = keys::info(act);
        const bool wakes = in.hold || act == Act::UpsideDown;  // sensor, touch, tilt, shake: power back on
        if (m.powered_off() && wakes && act != Act::Noise) {
          wake();
          continue;
        }
        if (in.hold) {
          held[size_t(act)] = true;
          down_keys[e.key.keysym.sym] = act;
          if (act == Act::Shake) shake = true;
          if (act == Act::Noise) noise = true;
          continue;
        }
        switch (act) {
          case Act::Quit: running = false; break;
          case Act::OpenPack:
            std::snprintf(pack_input, sizeof pack_input, "%s", cfg.pack_path.c_str());
            open_pack_popup = true;
            break;
          case Act::Bluetooth: set.w_ble = !set.w_ble; break;
          case Act::FunPanel: set.w_fun = !set.w_fun; break;
          case Act::Settings: set.w_settings = !set.w_settings; break;
          case Act::Pause:
            paused = !paused;
            if (out_dev) SDL_ClearQueuedAudio(out_dev);
            break;
          case Act::RealTime: set.realtime = !set.realtime; break;
          case Act::LcdDebug: send_ble({0xDB}, false); break;
          case Act::Reboot: reboot(true); break;
          case Act::RebootFresh: reboot(false); break;
          case Act::SleepMask: fit_mask(mask == 0 ? -1 : 0); break;
          case Act::CycleMask: fit_mask(mask >= 7 ? -1 : mask < 0 ? 0 : (mask == 0 ? 2 : mask + 1)); break;
          case Act::TestA: test_mode(false); break;
          case Act::TestSelect: test_mode(true); break;
          case Act::UpsideDown: orient = orient == 1 ? 0 : 1; break;
          case Act::Mute: set_muted(!set.muted); break;
          case Act::ViewToggle:
            set.full_view = !set.full_view;
            resize_window();
            break;
          case Act::Screenshot: save_screenshot(); break;
          case Act::Help: set.w_keys = !set.w_keys; break;
          case Act::GameControls:
            set_game_controls(!set.game_controls);
            note(set.game_controls ? "game controls on: " + kb.label(Act::GameAntenna1) + "/" + kb.label(Act::GameAntenna2) + "/" +
                                         kb.label(Act::GameAntenna3) + "/" + kb.label(Act::GameAntenna4) + " = antenna, " +
                                         kb.label(Act::GameTongue) + " = tongue, " + kb.label(Act::GameTail) + " = tail"
                                   : std::string("game controls off: Furby keys"));
            break;
          default: break;
        }
      }
    }
    apply_held();
    apply_sensors();
    apply_caps();

    // ---- emulation ----
    const auto now = clock::now();
    const double dt = std::chrono::duration<double>(now - frame_start).count();
    frame_start = now;
    if (!paused && !trapped && !m.powered_off()) {
      wall_emulated += dt;
      const double target = set.realtime ? wall_emulated : 1e300;
      const auto e0 = clock::now();
      const auto deadline = e0 + std::chrono::milliseconds(15);
      while (m.seconds() < target) {
        update_accel();
        if (!breakpoints.empty()) {  // instruction by instruction while breakpoints are set
          bool hit = false;
          for (int i = 0; i < 4096 && !hit; ++i) {
            if (!m.step()) break;
            if (breakpoints.count(m.soc.cpu().pc22())) hit = true;
          }
          if (hit) {
            paused = true;
            char b[64];
            std::snprintf(b, sizeof b, "breakpoint at %06X", m.soc.cpu().pc22());
            note(b);
            set.w_cpu = true;
            break;
          }
          if (m.soc.cpu().trapped()) trapped = true;
        } else if (m.run(4096) < 4096) {
          if (!m.powered_off()) trapped = true;
        }
        if (m.powered_off()) {
          note("powered off (firmware sent nRF request 0D); touch a sensor (1-7), tilt or shake to wake");
          if (out_dev) SDL_ClearQueuedAudio(out_dev);
          break;
        }
        for (size_t i = 0; i < sched.size();) {
          if (m.seconds() < sched[i].t) {
            ++i;
            continue;
          }
          if (sched[i].level < 0) m.gpio.release_input(sched[i].port, sched[i].mask);
          else m.gpio.drive_input(sched[i].port, sched[i].mask, sched[i].level ? sched[i].mask : 0);
          m.sync();
          sched.erase(sched.begin() + long(i));
        }
        while (resets_seen < m.resets.size()) {
          const auto& e = m.resets[resets_seen++];
          const std::string boots = m.cpu_held() ? "the boot ROM waits (USB loop)" : "boots " + m.boot_image_note;
          note(std::string("chip reset (") + (e.kind == GplWatchdog::Reset::System ? "system" : "CPU") + "): " + e.reason +
               "; " + boots);
          log_ble(2, "chip reset: " + e.reason + "; " + boots);
          const bool was_busy = inj.busy();
          inj.on_chip_reset(e.at);
          if (was_busy && inj.phase() == ble::DlcInjector::Phase::Done) note("DLC injected: " + inj.log.back());
        }
        if (reboot_at >= 0 && m.seconds() >= reboot_at) {
          reboot_at = -1;
          reboot(true);
          break;
        }
        for (auto& gc : gp_cmds)
          if (!gc.second.empty() && m.seconds() >= gc.first) {
            send_ble(gc.second, false);
            gc.second.clear();
          }
        {
          std::lock_guard<std::mutex> lk(console_mu);
          for (auto& c : console_q) send_ble(c.bytes, c.raw);
          console_q.clear();
        }
        if (gatt.running()) service_gatt();
        if (stabilise_at >= 0 && m.seconds() >= stabilise_at) {
          stabilise_at = -1;
          stabilise();
        }
        if (force_at >= 0 && m.seconds() >= force_at) {
          force_at = -1;
          forcer.start(m, force_cli, force_cli_direct, force_cli_visual);
          log_ble(forcer.state() == StaticGlitchForcer::State::Failed ? 3 : 2, "Force static glitch: " + forcer.status());
        }
        if (stabiliser.busy() && stabiliser.pump(m, glitch_mon)) {
          log_ble(stabiliser.state() == StaticGlitchStabiliser::State::Failed ? 3 : 2, "Stabilise: " + stabiliser.status());
          note("Stabilise: " + stabiliser.status());
          if (stabiliser.state() == StaticGlitchStabiliser::State::Done) {
            glitch_rep = glitch_mon.check(m);
            glitch_stage = GlitchReport::None;
            glitch_writes_warned = false;
            show_glitch_notice = false;
          }
        }
        if (forcer.busy() && forcer.pump(m)) {
          const bool fin = !forcer.busy();
          log_ble(forcer.state() == StaticGlitchForcer::State::Failed ? 3 : 2, "Force static glitch: " + forcer.status());
          if (fin) note("Force static glitch: " + forcer.status());
        }
        if (dlc_at >= 0 && m.seconds() >= dlc_at) {
          dlc_at = -1;
          dlc_fast = dlc_cli_fast;
          if (dlc_cli_inject) {
            inj_opt.fast = dlc_fast;
            start_inject(dlc_cli);
          } else {
            start_dlc(dlc_cli);
          }
        }
        if (dlc_pick == 2 && dlc.state() == ble::DlcUploader::State::Done) {
          m.nrf.queue_app_write({0x72});  // slot table after (see on_gp)
          m.sync();
          dlc_pick = 3;
        } else if (dlc_pick == 2 && dlc.state() == ble::DlcUploader::State::Failed) {
          dlc_pick = 0;
        }
        if (dlc.state() == ble::DlcUploader::State::Sending) {
          const size_t before = m.nrf.queued();
          dlc.pump(m.nrf, m.seconds());
          if (m.nrf.queued() != before) m.sync();
        }
        if (inj.busy()) {
          const size_t before = m.nrf.queued();
          inj.pump(m.nrf, m.seconds());
          if (m.nrf.queued() != before) m.sync();
          if (inj.phase() == ble::DlcInjector::Phase::Done) note("DLC injected: " + inj.log.back());
          else if (inj.phase() == ble::DlcInjector::Phase::Failed) note("DLC injection " + inj.log.back());
        }
        if (trapped || clock::now() >= deadline) break;
      }
      emu_s += std::chrono::duration<double>(clock::now() - e0).count();
      if (trapped) {
        const auto& t = m.soc.cpu().trap();
        char b[160];
        std::snprintf(b, sizeof b, "CPU trap at %06X op %04X: %s", t.addr, t.op, t.reason.c_str());
        note(b);
      }
      // Sound: dynamic rate control (~100 ms queued; the ratio follows the smoothed queue level
      // within +-audio_stretch %, so emulation-vs-real-time differences don't cause gaps).
      if (have_audio) {
        const int rate = int(m.dac.service_hz() + 0.5);
        if (rate != out_rate) open_out(rate);
        fun.prepare(m);
        fun.audio(m.dac.out, rate);
        if (out_dev && !m.dac.out.empty()) {
          const double queued = double(SDL_GetQueuedAudioSize(out_dev)) / (4.0 * rate);
          if (queued < 0.4) {
            const double target_q = 0.10;
            rs_queue_avg += (queued - rs_queue_avg) * 0.02;
            const double dev = set.audio_stretch / 100.0;
            const double want = std::min(1.0 + dev, std::max(1.0 - dev, 1.0 + dev * (target_q - rs_queue_avg) / target_q));
            rs_ratio += (want - rs_ratio) * 0.01;
            const double ratio = rs_ratio;
            const size_t in_frames = m.dac.out.size() / 2;
            resampled.clear();
            while (rs_pos + 1.0 < double(in_frames) + 1.0) {
              const size_t i = size_t(rs_pos);
              const double f = rs_pos - double(i);
              const int16_t l0 = i ? m.dac.out[2 * (i - 1)] : rs_last_l, r0 = i ? m.dac.out[2 * (i - 1) + 1] : rs_last_r;
              const int16_t l1 = m.dac.out[2 * i], r1 = m.dac.out[2 * i + 1];
              resampled.push_back(int16_t(l0 + (l1 - l0) * f));
              resampled.push_back(int16_t(r0 + (r1 - r0) * f));
              rs_pos += 1.0 / ratio;
              if (size_t(rs_pos) >= in_frames) break;
            }
            rs_pos -= double(in_frames);
            if (rs_pos < 0) rs_pos = 0;
            rs_last_l = m.dac.out[2 * (in_frames - 1)];
            rs_last_r = m.dac.out[2 * (in_frames - 1) + 1];
            SDL_QueueAudio(out_dev, resampled.data(), Uint32(resampled.size() * sizeof(int16_t)));
            rs_ratio_sum += ratio;
            ++rs_ratio_n;
          } else {
            ++rs_dropped;
          }
        }
        m.dac.out.clear();
      }
      if (set.realtime && m.seconds() + 0.1 < target) wall_emulated = m.seconds();  // fell behind
    } else {
      m.dac.out.clear();
    }
    if (in_dev) {  // microphone samples for the ADC (bounded to ~0.5 s)
      int16_t buf[1024];
      Uint32 got;
      while ((got = SDL_DequeueAudio(in_dev, buf, sizeof buf)) > 0)
        for (Uint32 i = 0; i < got / 2; ++i) mic_q.push_back(buf[i]);
      while (mic_q.size() > 10000) mic_q.pop_front();
    }
    {  // speed (emulated seconds per wall second, over ~0.5 s)
      const double w = std::chrono::duration<double>(clock::now() - speed_at).count();
      if (w >= 0.5) {
        speed = (m.seconds() - speed_emu) / w;
        speed_emu = m.seconds();
        speed_at = clock::now();
      }
      (void)speed_wall;
    }

    // ---- static glitch guard (mod ROM) events ----
    if (set.detect_glitch && !m.powered_off() && m.seconds() >= guard_next) {
      guard_next = m.seconds() + 0.25;
      const auto g = m.sg_guard();
      if (g.fixes + g.guard_fixes < guard_fixes_seen || g.error < guard_error_seen) {  // rebooted: counters reset
        guard_fixes_seen = g.fixes + g.guard_fixes;
        guard_error_seen = g.error;
      }
      if (g.present && (g.fixes + g.guard_fixes != guard_fixes_seen || g.error != guard_error_seen)) {
        char b[200];
        if (g.error == 2 && guard_error_seen != 2) {
          std::snprintf(b, sizeof b, "Static glitch guard: SG-02, corrections failed (pointer %08X); the firmware halted "
                        "with the error screen. R reboots.", g.last_ptr);
          note(b);
          log_ble(3, b);
        } else if (g.error != 2) {
          std::snprintf(b, sizeof b, "Static glitch guard: SG-01, junk sequence pointer %08X corrected (%u so far)",
                        g.last_ptr, unsigned(g.fixes + g.guard_fixes));
          note(b);
          log_ble(2, b);
        }
        guard_fixes_seen = g.fixes + g.guard_fixes;
        guard_error_seen = g.error;
      }
      const auto v = m.vis_guard();  // no-visual-glitch mod ROM
      if (unsigned(v.rate_fixes + v.len_fixes) < vis_fixes_seen) vis_fixes_seen = v.rate_fixes + v.len_fixes;  // rebooted
      if (v.present && unsigned(v.rate_fixes + v.len_fixes) > vis_fixes_seen &&
          (vis_fixes_seen == 0 || m.seconds() >= vis_next_report)) {  // first at once, then at most every 5 s
        vis_next_report = m.seconds() + 5;
        char b[200];
        std::snprintf(b, sizeof b, "No-visual-glitch patch: speech decoder kept in bounds (bad rate %04X / length %u "
                      "replaced; %u so far). The eyes are safe.", v.last_rate, v.last_len, unsigned(v.rate_fixes + v.len_fixes));
        note(b);
        log_ble(2, b);
        vis_fixes_seen = v.rate_fixes + v.len_fixes;
      }
    }
    // ---- static glitch outcome: the live monitor, 4 times a second ----
    if (set.detect_glitch && !m.powered_off() && m.seconds() >= glitch_next) {
      glitch_next = m.seconds() + 0.25;
      glitch_rep = glitch_mon.check(m);
      if (glitch_rep.stage > glitch_stage) {  // escalation: say what is new
        if (glitch_stage == GlitchReport::None) glitch_at = m.seconds();
        glitch_stage = glitch_rep.stage;
        const std::string b = "STATIC GLITCH (" + std::string(GlitchReport::stage_name(glitch_rep.stage)) + "): " +
                              glitch_rep.summary();
        note(b);
        log_ble(3, b);
        // the notice opens at the first sign and again when the flash map breaks (the serious stage)
        if (glitch_rep.stage == GlitchReport::JunkScript || glitch_rep.stage == GlitchReport::FlashMapDestroyed ||
            glitch_at == m.seconds())
          show_glitch_notice = true;
      }
      if (glitch_rep.flash_writes_after_destroyed && !glitch_writes_warned) {
        glitch_writes_warned = true;
        note("STATIC GLITCH: the flash was written while its translation table was destroyed; reboot with fresh NAND");
        log_ble(3, "STATIC GLITCH: " + std::to_string(glitch_rep.flash_writes_after_destroyed) +
                       " flash writes after the table broke: the emulated NAND may now be damaged");
        show_glitch_notice = true;
      }
    }

    if (!paused) fun.visual(m);  // Fun -> eye corruption (cel buffers only)

    // ---- picture ----
    const auto r0 = clock::now();
    if (set.full_view) {
      unsigned fw, fh;
      img = m.renderer.render(&fw, &fh);
      img_w = fw;
      img_h = fh;
    } else {
      compose_eyes(m, set.backlight_effect, &img);
      img_w = kEyesW;
      img_h = kEye;
    }
    render_s += std::chrono::duration<double>(clock::now() - r0).count();
    ++renders;
    if (!tex || tex_w != img_w || tex_h != img_h) {
      if (tex) SDL_DestroyTexture(tex);
      tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, int(img_w), int(img_h));
      tex_w = img_w;
      tex_h = img_h;
    }
    SDL_UpdateTexture(tex, nullptr, img.data(), int(img_w * sizeof(uint32_t)));

    // ---- GUI ----
    ImGui_ImplSDLRenderer2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();
    float menu_h = 0;
    if (ImGui::BeginMainMenuBar()) {
      menu_h = ImGui::GetWindowSize().y;
      if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open ROM Pack...", kbl(keys::Act::OpenPack))) {
          std::snprintf(pack_input, sizeof pack_input, "%s", cfg.pack_path.c_str());
          open_pack_popup = true;
        }
        ImGui::SetItemTooltip("You can also drop a .fcrom file on the window.");
        ImGui::Separator();
        if (ImGui::MenuItem("Save Screenshot", kbl(keys::Act::Screenshot))) save_screenshot();
        if (ImGui::MenuItem("Settings...", kbl(keys::Act::Settings), set.w_settings)) set.w_settings = !set.w_settings;
        ImGui::Separator();
        if (ImGui::MenuItem("Quit", kbl(keys::Act::Quit))) running = false;
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Emulation")) {
        if (ImGui::MenuItem(paused ? "Resume" : "Pause", kbl(keys::Act::Pause))) {
          paused = !paused;
          if (out_dev) SDL_ClearQueuedAudio(out_dev);
        }
        ImGui::MenuItem("Limit to Real Time", kbl(keys::Act::RealTime), &set.realtime);
        ImGui::Separator();
        if (ImGui::MenuItem("Reboot", kbl(keys::Act::Reboot))) reboot(true);
        ImGui::SetItemTooltip("Restart every chip; the NAND (saved state, DLC slots) is kept.");
        if (ImGui::MenuItem("Reboot with Fresh NAND", kbl(keys::Act::RebootFresh))) reboot(false);
        ImGui::SetItemTooltip("Restart from the NAND image as loaded, dropping everything written since.");
        if (ImGui::MenuItem("Power On", nullptr, false, m.powered_off())) wake();
        ImGui::Separator();
        if (ImGui::BeginMenu("Production Test")) {
          if (ImGui::MenuItem("Mode A (TM A01)", kbl(keys::Act::TestA))) test_mode(false);
          if (ImGui::MenuItem("Selection Window", kbl(keys::Act::TestSelect))) test_mode(true);
          ImGui::SetItemTooltip("In the selection window: 7 = A, 6 = B, 5 = C, 1-4 = D.\n"
                                "During a test, 7 (test contact) moves to the next test.");
          ImGui::EndMenu();
        }
        bool real = !set.hle_boot;
        if (ImGui::MenuItem("Boot Through the Internal ROM", nullptr, &real, m.soc.internal_rom_mapped()))
          set.hle_boot = !real;
        ImGui::SetItemTooltip("Takes effect at the next reboot.");
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Input")) {
        if (ImGui::BeginMenu("Accelerometer")) {
          for (int i = 0; i < 6; ++i)
            if (ImGui::MenuItem(kOrient[i].name, i == 1 ? kbl(keys::Act::UpsideDown) : nullptr, orient == i)) orient = i;
          ImGui::Separator();
          ImGui::MenuItem("Shake", (kb.label(keys::Act::Shake) + " (hold)").c_str(), &shake);
          ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Sleep Mask")) {
          if (ImGui::MenuItem("None", nullptr, mask < 0)) fit_mask(-1);
          for (int i = 0; i < 8; ++i) {
            if (i == 1) continue;  // second sleep code: same effect
            if (ImGui::MenuItem(FurbyMachine::sleep_mask_name(i), i == 0 ? kbl(keys::Act::SleepMask) : nullptr, mask == i)) fit_mask(i);
          }
          ImGui::Separator();
          ImGui::TextDisabled("%s cycles the masks", kbl(keys::Act::CycleMask));
          ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Microphone")) {
          bool live = in_dev != 0;
          if (ImGui::MenuItem("Live Microphone", nullptr, &live, have_audio && use_live_mic)) open_mic(live);
          ImGui::MenuItem("Noise", (kb.label(keys::Act::Noise) + " (hold)").c_str(), &noise);
          ImGui::EndMenu();
        }
        ImGui::Separator();
        bool gc = set.game_controls;
        if (ImGui::MenuItem("Game Controls", kbl(keys::Act::GameControls), &gc)) set_game_controls(gc);
        ImGui::SetItemTooltip("Arrows = antenna 1-4, Z = tongue, X = tail (for game DLCs).");
        ImGui::MenuItem("Controls Panel", nullptr, &set.w_controls);
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Eyes", kbl(keys::Act::ViewToggle), !set.full_view)) {
          set.full_view = false;
          resize_window();
        }
        if (ImGui::MenuItem("Engine Frame (320x240)", kbl(keys::Act::ViewToggle), set.full_view)) {
          set.full_view = true;
          resize_window();
        }
        ImGui::Separator();
        if (ImGui::BeginMenu("Window Size")) {
          for (int s = 1; s <= 6; ++s) {
            char l[16];
            std::snprintf(l, sizeof l, "%dx", s);
            if (ImGui::MenuItem(l, nullptr, set.scale == s)) {
              set.scale = s;
              resize_window();
            }
          }
          ImGui::EndMenu();
        }
        ImGui::MenuItem("Eye Backlight", nullptr, &set.backlight_effect);
        ImGui::SetItemTooltip("Dim the eyes while the firmware has the backlight (IOB13) off.");
        ImGui::Separator();
        if (ImGui::MenuItem("Toolbar", nullptr, &set.toolbar)) resize_window();
        if (ImGui::MenuItem("Status Bar", nullptr, &set.status_bar)) resize_window();
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Tools")) {
        ImGui::MenuItem("Bluetooth", kbl(keys::Act::Bluetooth), &set.w_ble);
        ImGui::MenuItem("Controls", nullptr, &set.w_controls);
        ImGui::Separator();
        if (ImGui::MenuItem("Cycle LCD Debug Page", kbl(keys::Act::LcdDebug))) send_ble({0xDB}, false);
        ImGui::SetItemTooltip("Bluetooth command DB: the firmware's own debug pages on the eyes.");
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Debug")) {
        ImGui::MenuItem("CPU", nullptr, &set.w_cpu);
        ImGui::MenuItem("Memory", nullptr, &set.w_mem);
        ImGui::MenuItem("I/O Registers", nullptr, &set.w_io);
        ImGui::MenuItem("Firmware State", nullptr, &set.w_state);
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Fun")) {
        // Controlled glitches (fun_glitch.h). The full controls are in the Fun panel; this is the quick access.
        ImGui::MenuItem("Fun Panel", kbl(keys::Act::FunPanel), &set.w_fun);
        if (ImGui::MenuItem("Stop Eye and Sound Corruption", nullptr, false, fun_active())) fun_stop_all();
        ImGui::SeparatorText("Effects");
        const std::string eye_menu = std::string("Eye Corruption: ") + kFunVisShort[fun.visual_mode] + "###funeyes";
        if (ImGui::BeginMenu(eye_menu.c_str())) {
          for (int i = 0; i < 4; ++i)
            if (ImGui::MenuItem(kFunVisLong[i], nullptr, fun.visual_mode == i)) fun.visual_mode = i;
          ImGui::Separator();
          ImGui::SetNextItemWidth(180);
          ImGui::SliderInt("Level##eyes", &fun.visual_level, 1, 10);
          ImGui::EndMenu();
        }
        const std::string snd_menu = std::string("Sound Corruption: ") + kFunAudShort[fun.audio_mode] + "###funsound";
        if (ImGui::BeginMenu(snd_menu.c_str())) {
          for (int i = 0; i < 5; ++i)
            if (ImGui::MenuItem(kFunAudLong[i], nullptr, fun.audio_mode == i)) fun.audio_mode = i;
          ImGui::Separator();
          ImGui::SetNextItemWidth(180);
          ImGui::SliderInt("Level##sound", &fun.audio_level, 1, 10);
          ImGui::BeginDisabled(fun.audio_mode != fun::FunGlitch::JunkDecode && fun.audio_mode != fun::FunGlitch::AudioAll);
          ImGui::SetNextItemWidth(180);
          ImGui::SliderInt("Junk Harshness", &fun.junk_harshness, 1, 10);
          ImGui::EndDisabled();
          ImGui::EndMenu();
        }
        ImGui::SeparatorText("Corrupters");
        {
          const std::string nl = "Corrupt NAND (" + size_label(size_t(1) << nand_len_log2) + ", " +
                                 kFunNandTarget[nand_target] + ")";
          if (ImGui::MenuItem(nl.c_str(), nullptr, false, !m.powered_off())) fun_corrupt_nand();
          const std::string fl = "Corrupt Firmware (" + size_label(size_t(1) << fw_len_log2) + ", " +
                                 (fw_region == 0 ? "anywhere" : fw_region == 1 ? "code" : "data") + ")";
          if (ImGui::MenuItem(fl.c_str(), nullptr, false, !m.powered_off())) fun_corrupt_fw();
          char ul[48];
          std::snprintf(ul, sizeof ul, "Undo NAND (%zu)", fun.nand_edits());
          if (ImGui::MenuItem(ul, nullptr, false, fun.nand_edits() > 0)) fun_undo_nand();
          std::snprintf(ul, sizeof ul, "Undo Firmware (%zu)", fun.firmware_edits());
          if (ImGui::MenuItem(ul, nullptr, false, fun.firmware_edits() > 0 && !trapped)) fun_undo_fw();
        }
        ImGui::SeparatorText("Real Static Glitch");
        if (ImGui::BeginMenu("Force Static Glitch", !forcer.busy())) {
          for (size_t i = 0; i < 4; ++i) {
            const unsigned n = StaticGlitchForcer::kSpecifics[i];
            char label[32];
            std::snprintf(label, sizeof label, "Name %u  (%02X)", n, n);
            if (ImGui::MenuItem(label)) fun_force(n, force_direct, false);
          }
          ImGui::Separator();
          ImGui::MenuItem("Write the Pointer Directly", nullptr, &force_direct);
          if (ImGui::MenuItem("Visual Static (Eyes)")) fun_force(157, true, true);
          ImGui::EndMenu();
        }
        if (forcer.busy()) ImGui::TextDisabled("Forcing: %s", forcer.status().c_str());
        if (ImGui::MenuItem("Stabilise Firmware", nullptr, false,
                            glitch_stage != GlitchReport::None && !stabiliser.busy() && glitch_mon.has_snapshot()))
          stabilise();
        ImGui::EndMenu();
      }
      if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("Keyboard Shortcuts", kbl(keys::Act::Help), &set.w_keys);
        ImGui::Separator();
        if (ImGui::MenuItem("About furbulator")) open_about = true;
        ImGui::EndMenu();
      }
      ImGui::EndMainMenuBar();
    }

    // Toolbar: the everyday actions, one click away.
    float tool_h = 0;
    if (set.toolbar) {
      const ImGuiViewport* vp = ImGui::GetMainViewport();
      tool_h = ImGui::GetFrameHeight() + 14;
      ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + menu_h));
      ImGui::SetNextWindowSize(ImVec2(vp->Size.x, tool_h));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10, 7));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
      ImGui::Begin("##toolbar", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus);
      ImGui::GetWindowDrawList()->AddLine(ImVec2(vp->Pos.x, vp->Pos.y + menu_h + tool_h - 1),
                                          ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + menu_h + tool_h - 1),
                                          ui::u32(ui::kBorder));
      const float bw = ImGui::CalcTextSize("Resume").x + ImGui::GetStyle().FramePadding.x * 2;
      if (ui::toggle_button(paused ? "Resume" : "Pause", paused, ImVec2(bw, 0))) {
        paused = !paused;
        if (out_dev) SDL_ClearQueuedAudio(out_dev);
      }
      ImGui::SetItemTooltip("Pause or resume the emulation (%s)", kbl(keys::Act::Pause));
      ImGui::SameLine();
      if (m.powered_off()) {
        if (ui::primary_button("Power On")) wake();
      } else if (ImGui::Button("Reboot")) {
        reboot(true);
      }
      if (m.powered_off()) ImGui::SetItemTooltip("The Furby switched itself off");
      else ImGui::SetItemTooltip("Restart, keeping the NAND (%s)", kbl(keys::Act::Reboot));
      ui::vdivider();
      if (ui::toggle_button("Eyes", !set.full_view)) {
        set.full_view = false;
        resize_window();
      }
      ImGui::SameLine(0, 2);
      if (ui::toggle_button("Engine", set.full_view)) {
        set.full_view = true;
        resize_window();
      }
      ImGui::SetItemTooltip("Eyes or the whole 320x240 engine frame (%s)", kbl(keys::Act::ViewToggle));
      ui::vdivider();
      if (ui::toggle_button(set.muted ? "Muted" : "Sound", !set.muted)) set_muted(!set.muted);
      ImGui::SetItemTooltip("Sound on or off (%s)", kbl(keys::Act::Mute));
      ImGui::SameLine();
      if (ui::toggle_button("Real Time", set.realtime)) set.realtime = !set.realtime;
      ImGui::SetItemTooltip("Limit the speed to real time (%s); off runs as fast as it can", kbl(keys::Act::RealTime));
      ImGui::SameLine();
      if (ui::toggle_button("Game Keys", set.game_controls)) set_game_controls(!set.game_controls);
      ImGui::SetItemTooltip("Keys for game DLCs: %s %s %s %s = antenna 1-4, %s = tongue, %s = tail (%s)",
                            kbl(keys::Act::GameAntenna1), kbl(keys::Act::GameAntenna2), kbl(keys::Act::GameAntenna3),
                            kbl(keys::Act::GameAntenna4), kbl(keys::Act::GameTongue), kbl(keys::Act::GameTail),
                            kbl(keys::Act::GameControls));
      // Panels on the right.
      const char* const kRight[] = {"Fun", "Controls", "Bluetooth"};
      float rw = 0;
      for (const char* l : kRight) rw += ImGui::CalcTextSize(l).x + ImGui::GetStyle().FramePadding.x * 2;
      rw += ImGui::GetStyle().ItemSpacing.x;
      const float rx = ImGui::GetWindowContentRegionMax().x - rw;
      ImGui::SameLine();
      if (rx > ImGui::GetCursorPosX() + 8) ImGui::SetCursorPosX(rx);
      if (ui::toggle_button("Fun", set.w_fun)) set.w_fun = !set.w_fun;
      if (fun_active() || fun.nand_edits() || fun.firmware_edits()) {  // a dot while something is corrupted
        const ImVec2 r = ImGui::GetItemRectMax();
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(r.x - 5, ImGui::GetItemRectMin().y + 5), 3.5f,
                                                    ui::u32(fun_active() ? ui::kWarn : ui::kErr));
      }
      ImGui::SetItemTooltip("Controlled glitches, corrupters and the real static glitch (%s)", kbl(keys::Act::FunPanel));
      ImGui::SameLine();
      if (ui::toggle_button("Controls", set.w_controls)) set.w_controls = !set.w_controls;
      ImGui::SetItemTooltip("Sensors, touch pads, position and sleep mask");
      ImGui::SameLine();
      if (ui::toggle_button("Bluetooth", set.w_ble)) set.w_ble = !set.w_ble;
      ImGui::SetItemTooltip("App commands, DLC install and the Bluetooth LE server (%s)", kbl(keys::Act::Bluetooth));
      ImGui::End();
      ImGui::PopStyleVar(3);
    }
    const float bars_top = menu_h + tool_h;  // tool windows open below the bars

    // Status bar.
    float status_h = 0;
    if (set.status_bar) {
      const ImGuiViewport* vp = ImGui::GetMainViewport();
      status_h = ImGui::GetTextLineHeight() + 14;
      ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + vp->Size.y - status_h));
      ImGui::SetNextWindowSize(ImVec2(vp->Size.x, status_h));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 5));
      ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
      ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
      ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10, 0));
      ImGui::Begin("##status", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus);
      ImGui::GetWindowDrawList()->AddLine(ImVec2(vp->Pos.x, vp->Pos.y + vp->Size.y - status_h),
                                          ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y - status_h),
                                          ui::u32(ui::kBorder));
      const double wall_now = std::chrono::duration<double>(clock::now() - t0).count();
      const uint16_t mode = ram(0x53FC), pers = ram(0x4FDF);
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() - 2);
      if (trapped) ui::pill("Stopped", ui::kErr);
      else if (glitch_stage == GlitchReport::FlashMapDestroyed) ui::pill("Static glitch: flash map lost", ui::kErr);
      else if (glitch_rep.halted) ui::pill("Static glitch: halted", ui::kErr);
      else if (glitch_stage != GlitchReport::None) ui::pill("Static glitch", ui::kErr);
      else if (m.powered_off()) ui::pill("Off", ui::kMuted);
      else if (paused) ui::pill("Paused", ui::kWarn);
      else ui::pill("Running", ui::kOk);
      ImGui::SameLine();
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2);
      auto field = [](const char* label, const char* fmt, ...) {
        char b[160];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        ImGui::TextDisabled("%s", label);
        ImGui::SameLine(0, 4);
        ImGui::TextUnformatted(b);
        ImGui::SameLine();
      };
      field("Time", "%.1f s", m.seconds());
      field("Speed", "%.0f%%%s", speed * 100, set.realtime ? "" : " (no limit)");
      field("Mode", "%s", mode_name(mode));
      if (ram(0x4370) != 1) field("State", "%s", app_state_name(ram(0x4370)));
      field("Personality", "%s", FurbyMachine::personality_name(pers));
      if (mask >= 0) field("Mask", "%s", FurbyMachine::sleep_mask_name(mask));
      if (!m.backlight() && !m.powered_off()) {
        ImGui::TextDisabled("Backlight off");
        ImGui::SameLine();
      }
      if (set.game_controls) {
        ImGui::TextColored(ui::kInfo, "Game keys");
        ImGui::SameLine();
      }
      if (fun_active()) {
        std::string f = "Fun:";
        if (fun.visual_mode) f += std::string(" eyes ") + kFunVisShort[fun.visual_mode];
        if (fun.audio_mode) f += std::string(fun.visual_mode ? "," : "") + " sound " + kFunAudShort[fun.audio_mode];
        ImGui::TextColored(ui::kWarn, "%s", f.c_str());
        ImGui::SetItemTooltip("Eye / sound corruption is on (Fun panel, %s)", kbl(keys::Act::FunPanel));
        ImGui::SameLine();
      }
      if (fun.nand_edits() || fun.firmware_edits()) {
        ImGui::TextColored(ui::kErr, "Corrupted");
        ImGui::SetItemTooltip("%zu NAND and %zu firmware corruptions not undone", fun.nand_edits(), fun.firmware_edits());
        ImGui::SameLine();
      }
      if (glitch_stage != GlitchReport::None) {
        ImGui::TextColored(ui::kErr, "%s reboots", kbl(keys::Act::Reboot));
        ImGui::SameLine();
      }
      if (!status_msg.empty() && wall_now < status_msg_until) {
        // Latest message, right-aligned and cut to the space left.
        const float avail = ImGui::GetContentRegionAvail().x;
        std::string msg = status_msg;
        while (!msg.empty() && ImGui::CalcTextSize(msg.c_str()).x > avail - 8) msg.pop_back();
        if (msg.size() < status_msg.size() && msg.size() > 3) msg.replace(msg.size() - 3, 3, "...");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, avail - ImGui::CalcTextSize(msg.c_str()).x));
        ImGui::TextColored(ui::kWarn, "%s", msg.c_str());
        ImGui::SetItemTooltip("%s", status_msg.c_str());
      } else {
        ImGui::NewLine();
      }
      ImGui::End();
      ImGui::PopStyleVar(4);
    }

    // Bluetooth console.
    if (set.w_ble) {
      ui::place_window(12, 12, 560, 440, bars_top);
      if (ImGui::Begin("Bluetooth", &set.w_ble)) {
        const bool xfer = inj.busy() || dlc.state() == ble::DlcUploader::State::Announced ||
                          dlc.state() == ble::DlcUploader::State::Sending ||
                          dlc.state() == ble::DlcUploader::State::WaitingResult;
        if (xfer) {  // a running DLC transfer stays visible whichever tab is open
          const auto& u = inj.busy() ? inj.uploader() : dlc;
          ImGui::ProgressBar(u.size() ? float(u.sent()) / float(u.size()) : 0.f, ImVec2(-1, 0),
                             (inj.busy() ? inj.status() : dlc.status()).c_str());
        }
        if (ImGui::BeginTabBar("##bletabs")) {
          if (ImGui::BeginTabItem("Console")) {
            ui::hint("App writes to GeneralPlusWrite (bluefluff format), carried over the inferred nRF link.");
            ImGui::SetNextItemWidth(-ImGui::CalcTextSize("raw  Send").x - 70);
            bool enter = ImGui::InputTextWithHint("##blein", "hex bytes, e.g. 20 06", ble_input, sizeof ble_input,
                                                 ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            ImGui::Checkbox("raw", &ble_raw);
            ImGui::SetItemTooltip("Send nRF->GP link records ([len][cmd]...) instead");
            ImGui::SameLine();
            if (ui::primary_button("Send") || enter) {
              std::vector<uint8_t> b;
              if (ble::parse_hex_bytes(ble_input, &b) && (ble_raw || b.size() <= 29)) request_send(b, ble_raw);
              else note("Bluetooth console: expected hex bytes (max 29)");
              ImGui::SetKeyboardFocusHere(-1);
            }
            ImGui::TextDisabled("Show");
            ImGui::SameLine();
            ImGui::Checkbox("Sensor stream (21)", &set.show_sensor_stream);
            ImGui::SameLine();
            ImGui::Checkbox("nRF requests", &set.show_nrf_requests);
            ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize("Clear").x - 8);
            if (ImGui::SmallButton("Clear")) ble_log.clear();
            ImGui::BeginChild("##blelog", ImVec2(0, 0), ImGuiChildFlags_Borders);
            {
              ui::Mono log_mono;
              for (const auto& l : ble_log) {
                if (l.kind == 2 && !set.show_nrf_requests) continue;
                const ImVec4 col = l.kind == 0   ? ui::kInfo
                                   : l.kind == 1 ? ui::kOk
                                   : l.kind == 3 ? ui::kErr
                                                 : ui::kMuted;
                ImGui::TextColored(col, "%8.2f %s %s", l.t, l.kind == 0 ? "->" : l.kind == 3 ? "!!" : "<-", l.text.c_str());
              }
            }
            if (ble_log_scroll) ImGui::SetScrollHereY(1.0f);
            ble_log_scroll = false;
            ImGui::EndChild();
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("Commands")) {
            struct Preset { const char* label; std::vector<uint8_t> b; const char* tip; };
            static const Preset kPresets[] = {
                {"Firmware version", {0xFE}, "FE -> FE 04"},
                {"ImHere", {0x20, 0x06}, "20 06 -> 22 + 18 bytes (ID, mood)"},
                {"App mode on", {0x20, 0x02}, "20 02 -> 20 04 EnteredAppMode"},
                {"Sensor stream on", {0x20, 0x0D}, "20 0D (in app mode) -> 21 ... ~30/s"},
                {"Sensor stream off", {0x20, 0x0E}, "20 0E"},
                {"LCD debug menu", {0xDB}, "DB cycles the firmware's debug pages"},
                {"Eyes off", {0xCD, 0x00}, "CD 00 -> backlight off, 20 18"},
                {"Eyes on", {0xCD, 0x01}, "CD 01 -> backlight on, 20 17"},
                {"Slots info", {0x72}, "72 -> DLC slot table"},
            };
            int n = 0;
            for (const auto& p : kPresets) {
              if (n++ % 3) ImGui::SameLine();
              if (ImGui::Button(p.label, ImVec2(160, 0))) request_send(p.b, false);
              if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", p.tip);
            }
            ImGui::ColorEdit3("##ant", antenna_rgb, ImGuiColorEditFlags_NoInputs);
            ImGui::SameLine();
            if (ImGui::Button("Set antenna colour (14)"))
              send_ble({0x14, uint8_t(antenna_rgb[0] * 255), uint8_t(antenna_rgb[1] * 255), uint8_t(antenna_rgb[2] * 255)},
                       false);
            ImGui::SetNextItemWidth(240);
            ImGui::InputInt4("##act", act);
            for (int& v : act) v = std::max(0, std::min(255, v));
            ImGui::SameLine();
            if (ImGui::Button("Trigger action (13)"))
              request_send({0x13, 0x00, uint8_t(act[0]), uint8_t(act[1]), uint8_t(act[2]), uint8_t(act[3])}, false);
            if (act[0] == 0x21 && act[3] > 128) {
              ImGui::SameLine();
              ImGui::TextColored(ui::kErr, "static glitch");
            }
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("13 00 input index subindex specific (bluefluff action list).\n"
                                "Input 33 = names; specific > 128 is out of range (the 'static glitch').");
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("DLC")) {
            const bool busy = dlc.state() == ble::DlcUploader::State::Announced ||
                              dlc.state() == ble::DlcUploader::State::Sending ||
                              dlc.state() == ble::DlcUploader::State::WaitingResult || inj.busy();
            // ---- automatic injection
            ImGui::TextDisabled("Inject: reads the slots, makes room, uploads, checks the stored copy, loads and "
                                "activates (dropping a .dlc does the same).");
            ImGui::SetNextItemWidth(-170);
            ImGui::InputTextWithHint("##dlcpath", "path to a .dlc file", dlc_path, sizeof dlc_path);
            ImGui::SameLine();
            ImGui::BeginDisabled(busy || m.powered_off());
            if (ImGui::Button("Inject", ImVec2(80, 0))) start_inject(dlc_path);
            ImGui::SameLine();
            if (ImGui::Button("Upload", ImVec2(80, 0))) start_dlc(dlc_path);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Upload only (50 + FileWrite); load and activate by hand below");
            ImGui::Checkbox("Activate", &inj_opt.activate);
            ImGui::SameLine();
            ImGui::Checkbox("Make room", &inj_opt.make_room);
            if (ImGui::IsItemHovered())
              ImGui::SetTooltip("Deactivate the active DLC (frees A:\\Downloads), delete slots with the same name and, if no "
                                "empty slot is big enough, the smallest filled one that is");
            ImGui::SameLine();
            ImGui::BeginDisabled(!inj.busy());
            if (ImGui::Button("Cancel")) inj.cancel("cancelled");
            ImGui::EndDisabled();
            inj_opt.fast = dlc_fast;
            if (inj.phase() != ble::DlcInjector::Phase::Idle) {
              const auto& u = inj.uploader();
              if (inj.phase() == ble::DlcInjector::Phase::Uploading)
                ImGui::ProgressBar(u.size() ? float(u.sent()) / float(u.size()) : 0.f, ImVec2(-1, 0));
              const ImVec4 col = inj.phase() == ble::DlcInjector::Phase::Failed ? ui::kErr
                                 : inj.phase() == ble::DlcInjector::Phase::Done ? ui::kOk
                                                                                 : ui::kText;
              ImGui::TextColored(col, "%s", inj.status().c_str());
              if (inj.phase() == ble::DlcInjector::Phase::Done) {
                if (inj.firmware()) {
                  ImGui::TextWrapped("%s", m.booted_update() ? "Running the injected firmware (emulator model of the update step)."
                                                            : "Firmware staged; it runs after the Furby's reset.");
                } else {
                  ImGui::BeginDisabled(m.powered_off());
                  if (ImGui::Button("Play DLC (input 75)")) request_send({0x10, 0x00, 0x4B}, false);
                  ImGui::EndDisabled();
                  ImGui::SameLine();
                  ImGui::TextDisabled("a content DLC plays through action input 75 (refused with 20 07 while the Furby talks)");
                }
              }
              if (ImGui::TreeNode("Injection steps")) {
                for (const auto& l : inj.log) ImGui::BulletText("%s", l.c_str());
                ImGui::TreePop();
              }
            }
            if (!inj_msg.empty()) ImGui::TextColored(ui::kErr, "%s", inj_msg.c_str());
            // ---- builder
            if (ImGui::TreeNode("Build a DLC")) {
              ImGui::TextDisabled("Make a DLC from a stock one with your sounds / eye cels, or wrap a firmware.");
              ImGui::RadioButton("From a .dlc", &build_src, 0);
              ImGui::SameLine();
              ImGui::RadioButton("Firmware: the loaded ROM pack", &build_src, 1);
              ImGui::SameLine();
              ImGui::RadioButton("Firmware: a GameCode.bin / .fcrom", &build_src, 2);
              if (build_src != 1) {
                ImGui::SetNextItemWidth(-1);
                ImGui::InputTextWithHint("##buildbase", build_src == 0 ? "base .dlc (e.g. a Connect World tu*.dlc)" : "GameCode.bin or .fcrom",
                                         build_base, sizeof build_base);
              } else {
                ImGui::TextDisabled("%s", cfg.pack_path.empty() ? "(no ROM pack loaded: File -> Open ROM pack)" : cfg.pack_path.c_str());
              }
              if (build_src == 0) {
                ImGui::TextDisabled("Edits, one per line:  clip N=sound.wav   cel N=eye.png@PALETTE   section NAME=file");
                ImGui::InputTextMultiline("##buildedits", build_edits, sizeof build_edits, ImVec2(-1, ImGui::GetTextLineHeight() * 5));
                if (ImGui::Button("List clips / cels")) {
                  build_log.clear();
                  dlcedit::File f;
                  std::string e2;
                  if (!dlcedit::read_file(build_base, &f, &e2)) {
                    build_log.push_back(e2);
                    build_ok = false;
                  } else {
                    const auto cl = dlcedit::clips(f);
                    char b[160];
                    std::snprintf(b, sizeof b, "%s DLC: %zu sections, %zu clips, %u cels, %u palettes", f.firmware() ? "firmware" : "content",
                                  f.sections.size(), cl.size(), dlcedit::cel_count(f), dlcedit::palette_count(f));
                    build_log.push_back(b);
                    std::string line;
                    for (size_t i = 0; i < cl.size(); ++i) {
                      std::snprintf(b, sizeof b, "clip %zu %.2fs", i, cl[i].seconds());
                      line += (line.empty() ? "" : ",  ") + std::string(b);
                      if (i % 6 == 5 || i + 1 == cl.size()) build_log.push_back(line), line.clear();
                    }
                    build_ok = true;
                  }
                }
                ImGui::SameLine();
                ImGui::TextDisabled("clips keep their length: longer audio is cut, shorter is padded");
              }
              ImGui::SetNextItemWidth(-1);
              ImGui::InputTextWithHint("##buildout", "output .dlc", build_out, sizeof build_out);
              auto build = [&]() -> bool {
                build_log.clear();
                dlcedit::File f;
                std::string e2, line;
                bool ok = true;
                if (build_src == 0) ok = dlcedit::read_file(build_base, &f, &e2);
                else ok = dlcedit::apply_edit(f, "firmware=" + (build_src == 1 ? cfg.pack_path : std::string(build_base)), &line, &e2);
                if (ok && !line.empty()) build_log.push_back(line);
                if (ok && build_src == 0) {
                  std::istringstream in(build_edits);
                  for (std::string l; ok && std::getline(in, l);) {
                    if (l.find_first_not_of(" \t\r") == std::string::npos || l[l.find_first_not_of(" \t")] == '#') continue;
                    ok = dlcedit::apply_edit(f, l, &line, &e2);
                    if (ok) build_log.push_back(line);
                  }
                }
                if (ok) ok = dlcedit::write_file(build_out, f, &e2);
                if (!ok) {
                  build_log.push_back(e2);
                  build_ok = false;
                  return false;
                }
                const auto bytes = dlcedit::write(f);
                char b[200];
                std::snprintf(b, sizeof b, "wrote %s (%zu bytes, Adler-32 %08X, uploads as %s)", build_out, bytes.size(),
                              dlcedit::adler32(bytes), dlcedit::upload_name(build_out).c_str());
                build_log.push_back(b);
                build_ok = true;
                std::snprintf(dlc_path, sizeof dlc_path, "%s", build_out);
                return true;
              };
              if (ImGui::Button("Build")) build();
              ImGui::SameLine();
              ImGui::BeginDisabled(busy || m.powered_off());
              if (ImGui::Button("Build & inject") && build()) start_inject(build_out);
              ImGui::EndDisabled();
              for (const auto& l : build_log)
                ImGui::TextColored(build_ok ? ui::kOk : ui::kErr, "%s", l.c_str());
              if (build_src != 0)
                ImGui::TextDisabled("A firmware DLC is staged as A:\\Downloads\\DLCCode.bin; activating it resets the Furby "
                                    "(watchdog). What applies it after the reset is not in GameCode (bonus/dlc-injection.md).");
              ImGui::TreePop();
            }
            ImGui::Separator();
            ImGui::TextDisabled("Manual: upload like the app, then load / activate by slot.");
            ImGui::Checkbox("Fast (as fast as the firmware takes it; app pace is ~4 kB/s)", &dlc_fast);
            if (dlc.state() != ble::DlcUploader::State::Idle) {
              ImGui::ProgressBar(dlc.size() ? float(dlc.sent()) / float(dlc.size()) : 0.f, ImVec2(-1, 0));
              ImGui::TextWrapped("%s", dlc.status().c_str());
            }
            if (!dlc_msg.empty()) ImGui::TextColored(ui::kErr, "%s", dlc_msg.c_str());
            if (!dlc_slot_note.empty()) ImGui::TextColored(ui::kOk, "%s", dlc_slot_note.c_str());
            ImGui::Separator();
            if (ImGui::Button("Slots info (72)")) request_send({0x72}, false);
            if (slots_known) {
              ImGui::SameLine();
              ImGui::TextDisabled("filled %04X, active %04X", slots_filled, slots_active);
              for (int i = 0; i < 16; ++i) {
                const bool fil = slots_filled & (1u << i), act = slots_active & (1u << i);
                if (!fil && !act) continue;
                ImGui::Text("  slot %2d: %s", i, act ? "active" : "filled");
              }
            }
            ImGui::SetNextItemWidth(90);
            ImGui::InputInt("Slot", &dlc_slot);
            dlc_slot = std::max(0, std::min(15, dlc_slot));
            const uint8_t sl = uint8_t(dlc_slot);
            if (ImGui::Button("Info (73)")) request_send({0x73, sl}, false);
            ImGui::SameLine();
            if (ImGui::Button("Load (60)")) request_send({0x60, sl}, false);
            ImGui::SameLine();
            if (ImGui::Button("Activate loaded (61)")) request_send({0x61}, false);
            ImGui::SameLine();
            if (ImGui::Button("Deactivate (62)")) request_send({0x62, sl}, false);
            ImGui::SameLine();
            if (ImGui::Button("Delete (74)")) request_send({0x74, sl}, false);
            ImGui::TextDisabled("Once loaded and activated, the content plays through action input 75 (tu... files) or "
                                "73 (tr... files), e.g. Trigger action 75 0 0 2. Slot 7 holds the factory DLC.");
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("LE Server")) {
            if (!ble::GattServer::available()) {
              ImGui::TextWrapped("Not available in this build (Linux needs GIO: install libglib2.0-dev).");
            } else {
              const bool linux = std::strcmp(ble::GattServer::backend(), "BlueZ") == 0;
              ImGui::TextWrapped("Makes this computer advertise itself as the emulated Furby with the Fluff service, so "
                                 "the official app, bluefluff or the furby-web-bluetooth page can connect to it. %s",
                                 linux ? "The adapter must support the LE peripheral role."
                                       : (std::strcmp(ble::GattServer::backend(), "Windows") == 0
                                              ? "The advertisement carries the service UUID; its name is the "
                                                "computer's Bluetooth name (Settings > Bluetooth & devices)."
                                              : "The Mac must advertise as itself: apps find the Fluff service UUID."));
              static char adapter_b[32] = "";
              if (!adapter_b[0]) std::snprintf(adapter_b, sizeof adapter_b, "%s", set.ble_adapter.c_str());
              if (linux) {  // Windows and macOS: the system's own adapter
                ImGui::SetNextItemWidth(100);
                ImGui::InputText("Adapter", adapter_b, sizeof adapter_b);
                ImGui::SameLine();
              }
              if (!gatt.running()) {
                if (ImGui::Button("Start")) {
                  set.ble_adapter = adapter_b;
                  start_gatt();
                }
              } else if (ImGui::Button("Stop")) {
                gatt.stop();
                log_ble(0, "Bluetooth LE server stopped");
              }
              ImGui::SameLine();
              ImGui::Checkbox("Start with the emulator", &set.ble_autostart);
              ImGui::TextColored(gatt.running() ? ui::kOk : ui::kMuted, "%s",
                                 gatt.running() ? gatt.status().c_str() : (gatt_err.empty() ? "stopped" : gatt_err.c_str()));
            }
            ImGui::EndTabItem();
          }
          ImGui::EndTabBar();
        }
      }
      ImGui::End();
    }

    // Controls.
    if (set.w_controls) {
      ui::place_window(ImGui::GetMainViewport()->Size.x - 340, 12, 320,
                       std::max(300.0f, ImGui::GetMainViewport()->Size.y - bars_top - status_h - 24), bars_top);
      if (ImGui::Begin("Controls", &set.w_controls)) {
        const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        ImGui::SeparatorText("Sensors");
        ImGui::SameLine();
        ui::help_marker("Hold a button, or its key (Settings -> Keys), to press a sensor.");
        for (int i = 0; i < 7; ++i) {
          if (i % 2) ImGui::SameLine();
          ImGui::Button(kSensor[i].name, ImVec2(half, 0));
          sensor_gui[i] = ImGui::IsItemActive();
          if (ImGui::IsItemActivated() && m.powered_off()) wake();
        }
        ImGui::SeparatorText("Touch Pads");
        ImGui::SameLine();
        ui::help_marker("Hold a button or its key. Left and right together are a hug.");
        for (int i = 0; i < 4; ++i) {
          if (i % 2) ImGui::SameLine();
          ImGui::Button(kCapName[i], ImVec2(half, 0));
          cap_gui[i] = ImGui::IsItemActive();
          if (ImGui::IsItemActivated() && m.powered_off()) wake();
        }
        ImGui::SeparatorText("Position");
        ImGui::SetNextItemWidth(-1);
        ImGui::Combo("##orient", &orient, [](void*, int i) { return kOrient[i].name; }, nullptr, 6);
        ImGui::Checkbox("Shake", &shake);
        ImGui::SameLine(half + ImGui::GetStyle().ItemSpacing.x + ImGui::GetStyle().WindowPadding.x);
        ImGui::Checkbox("Mic noise", &noise);
        ImGui::SeparatorText("Sleep Mask");
        int sel = mask < 0 ? 0 : (mask <= 1 ? 1 : mask);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##mask", &sel, [](void*, int row) {
              return FurbyMachine::sleep_mask_name(row == 0 ? -1 : (row == 1 ? 0 : row));
            }, nullptr, 8)) fit_mask(sel == 0 ? -1 : (sel == 1 ? 0 : sel));
        ImGui::SeparatorText("Power");
        if (m.powered_off()) {
          ImGui::TextColored(ui::kWarn, "Switched off at %.1f s", m.powered_off_at());
          if (ui::primary_button("Power On", ImVec2(-1, 0))) wake();
        } else {
          if (ImGui::Button("Reboot", ImVec2(half, 0))) reboot(true);
          ImGui::SameLine();
          if (ImGui::Button("Reboot, Fresh NAND", ImVec2(half, 0))) reboot(false);
        }
      }
      ImGui::End();
    }

    // Settings.
    if (!set.w_settings) capture = -1;  // closing the window ends a key capture
    if (set.w_settings) {
      ui::place_window(120, 40, 520, 330, bars_top);
      if (ImGui::Begin("Settings", &set.w_settings)) {
        if (ImGui::BeginTabBar("##tabs")) {
          if (ImGui::BeginTabItem("General")) {
            if (ImGui::SliderInt("Window scale", &set.scale, 1, 8)) resize_window();
            ImGui::Checkbox("Real-time speed limit", &set.realtime);
            bool real = !set.hle_boot;
            if (ImGui::Checkbox("Boot through the internal ROM (next reboot)", &real)) set.hle_boot = !real;
            ImGui::Checkbox("Simulate the eye backlight (IOB13)", &set.backlight_effect);
            if (ImGui::Checkbox("Status bar", &set.status_bar)) resize_window();
            bool gc = set.game_controls;
            if (ImGui::Checkbox("Game controls (F2)", &gc)) set_game_controls(gc);
            ImGui::TextDisabled("Arrows = antenna 1-4, Z = tongue, X = tail, for game DLCs (UnderFurb, furbdoom).\n"
                                "Tilt and the sleep-mask key move to the Input menu while it is on.");
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("Audio")) {
            bool mu = set.muted;
            if (ImGui::Checkbox("Mute", &mu)) set_muted(mu);
            float st = float(set.audio_stretch);
            if (ImGui::SliderFloat("Max speed stretch %", &st, 0, 15, "%.1f")) set.audio_stretch = st;
            ImGui::TextDisabled("Larger = fewer gaps on a slow machine, at a lower pitch.");
            ImGui::Text("Output %d Hz, average ratio %.3f, %llu chunks dropped", out_rate,
                        rs_ratio_n ? rs_ratio_sum / double(rs_ratio_n) : 1.0, (unsigned long long)rs_dropped);
            bool live = in_dev != 0;
            if (ImGui::Checkbox("Live microphone", &live)) open_mic(live);
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("Media")) {
            ImGui::Text("Current: %s", cfg.pack_path.empty() ? "separate dump files" : ("ROM pack " + cfg.pack_path).c_str());
            static char pack_b[512];
            static bool pack_init = false;
            if (!pack_init) {
              std::snprintf(pack_b, sizeof pack_b, "%s", cfg.pack_path.c_str());
              pack_init = true;
            }
            ImGui::InputText("ROM pack (.fcrom)", pack_b, sizeof pack_b);
            if (ImGui::Button("Load pack and reboot")) load_pack(pack_b);
            ImGui::Separator();
            ImGui::TextDisabled("or separate files:");
            static char nand_b[512], spi_b[512], rom_b[512];
            static bool init = false;
            if (!init) {
              std::snprintf(nand_b, sizeof nand_b, "%s", cfg.nand_path.c_str());
              std::snprintf(spi_b, sizeof spi_b, "%s", cfg.spi_image.c_str());
              std::snprintf(rom_b, sizeof rom_b, "%s", cfg.rom_path.c_str());
              init = true;
            }
            ImGui::InputText("NAND image", nand_b, sizeof nand_b);
            ImGui::InputText("GameCode.bin (SPI)", spi_b, sizeof spi_b);
            ImGui::InputText("Internal ROM", rom_b, sizeof rom_b);
            if (ImGui::Button("Apply and reboot with these files")) {
              if (!exists(nand_b) || !exists(spi_b)) {
                note("Settings: NAND or GameCode file not found");
              } else {
                cfg.pack_path.clear();
                set.pack.clear();
                cfg.nand_path = nand_b;
                cfg.spi_image = spi_b;
                cfg.spi_path.clear();
                cfg.rom_path = exists(rom_b) ? rom_b : "";
                set.nand = cfg.nand_path;
                set.spi_image = cfg.spi_image;
                set.rom = cfg.rom_path;
                reboot(false);
              }
            }
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("Keys", nullptr, open_keys_tab ? ImGuiTabItemFlags_SetSelected : 0)) {
            ui::hint("Click a key to change it, then press the new key (with Ctrl, Shift or Alt if you like). "
                     "Esc cancels, Backspace removes the binding.");
            if (!capture_note.empty()) ImGui::TextColored(ui::kWarn, "%s", capture_note.c_str());
            ImGui::BeginChild("##keylist", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() - 4));
            const char* group = "";
            bool open = false;
            for (size_t i = 0; i < size_t(keys::Act::Count); ++i) {
              const keys::Act a = keys::Act(i);
              const keys::Info& in = keys::info(a);
              if (std::strcmp(group, in.group) != 0) {
                if (open) ImGui::EndTable();
                group = in.group;
                ImGui::SeparatorText(group);
                open = ImGui::BeginTable(group, 3, ImGuiTableFlags_SizingFixedFit);
                if (open) {
                  ImGui::TableSetupColumn("a", ImGuiTableColumnFlags_WidthStretch);
                  ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 150);
                  ImGui::TableSetupColumn("r", ImGuiTableColumnFlags_WidthFixed, 60);
                }
              }
              if (!open) continue;
              ImGui::PushID(int(i));
              ImGui::TableNextRow();
              ImGui::TableNextColumn();
              ImGui::AlignTextToFramePadding();
              ImGui::TextUnformatted(in.label);
              ImGui::TableNextColumn();
              const std::string k = kb.label(a);
              const bool cap = capture == int(i);
              if (ui::toggle_button(cap ? "Press a key..." : k.empty() ? "(none)" : k.c_str(), cap, ImVec2(-1, 0))) {
                capture = cap ? -1 : int(i);
                capture_note.clear();
              }
              ImGui::TableNextColumn();
              ImGui::BeginDisabled(kb.is_default(a));
              if (ImGui::SmallButton("Reset")) {
                const keys::Combo d = keys::info(a).def;
                capture_note.clear();
                for (keys::Act o : kb.conflicts(a, d)) {
                  kb.set(o, {});
                  capture_note += std::string(capture_note.empty() ? "" : ", ") + keys::info(o).label;
                }
                if (!capture_note.empty()) capture_note = keys::to_string(d) + " was taken: unbound " + capture_note;
                kb.set(a, d);
              }
              ImGui::EndDisabled();
              ImGui::PopID();
            }
            if (open) ImGui::EndTable();
            ImGui::EndChild();
            if (ImGui::Button("Reset All to Defaults")) {
              kb.reset();
              capture = -1;
              capture_note.clear();
            }
            ImGui::EndTabItem();
          }
          if (ImGui::BeginTabItem("Debug")) {
            ImGui::Checkbox("Print Bluetooth traffic in the terminal", &set.log_ble_to_terminal);
            ImGui::Checkbox("Warn before sending static-glitch commands (13 00 21 .. .. >128)", &set.warn_glitch);
            ImGui::Checkbox("Detect the static glitch (live: script, halts, decoder, flash map)", &set.detect_glitch);
            ImGui::Checkbox("Allow writes to I/O registers (Memory / I/O windows)", &io_writes);
            ImGui::Text("Machine: CPI %ld, video IRQ %.1f Hz, DAC fallback %.0f Hz", cfg.cpi, cfg.video_hz, cfg.dac_hz);
            ImGui::Text("Renders %llu (%.2f ms each), emulation time %.1f s", (unsigned long long)renders,
                        renders ? 1000.0 * render_s / double(renders) : 0.0, emu_s);
            ImGui::EndTabItem();
          }
          ImGui::EndTabBar();
          open_keys_tab = false;
        }
        ImGui::Separator();
        ImGui::TextDisabled("Saved to %s", settings_file.empty() ? "(no pref folder)" : settings_file.c_str());
      }
      ImGui::End();
    }

    // CPU.
    if (set.w_cpu) {
      ui::place_window(60, 50, 360, 420, bars_top);
      if (ImGui::Begin("CPU", &set.w_cpu)) {
        Unsp& cpu = m.soc.cpu();
        if (ImGui::Button(paused ? "Continue" : "Pause")) paused = !paused;
        ImGui::SameLine();
        ImGui::BeginDisabled(!paused || m.powered_off());
        if (ImGui::Button("Step")) m.step();
        ImGui::SameLine();
        if (ImGui::Button("Step 100"))
          for (int i = 0; i < 100 && m.step(); ++i) {}
        ImGui::SameLine();
        if (ImGui::Button("Step 1 ms")) {
          const double t = m.seconds() + 0.001;
          while (m.seconds() < t && m.step()) {}
        }
        ImGui::EndDisabled();
        ImGui::SeparatorText("Registers");
        {
          ui::Mono reg_mono;
          ImGui::Text("PC %06X   SR %04X   FR %04X", cpu.pc22(), cpu.reg(Unsp::SR), cpu.fr());
        }
        static const char* const kRegs[] = {"SP", "R1", "R2", "R3", "R4", "BP"};
        for (int i = 0; i < 6; ++i) {
          uint16_t v = cpu.reg(i);
          ImGui::SetNextItemWidth(70);
          if (i % 3) ImGui::SameLine();
          char id[8];
          std::snprintf(id, sizeof id, "%s", kRegs[i]);
          if (ImGui::InputScalar(id, ImGuiDataType_U16, &v, nullptr, nullptr, "%04X",
                                 ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue) &&
              paused)
            cpu.set_reg(i, v);
        }
        ui::hint("Register edits apply while paused (Enter).");
        ImGui::SeparatorText("Code at PC");
        {
          ui::Mono code_mono;
          for (int k = 0; k < 8; ++k) {
            const uint32_t a = cpu.pc22() + uint32_t(k);
            if (k == 0) ImGui::TextColored(ui::kAccentHi, "> %06X  %04X", a, m.soc.bus().cpu_read(a));
            else ImGui::Text("  %06X  %04X", a, m.soc.bus().cpu_read(a));
          }
        }
        if (cpu.trapped()) {
          const auto& t = cpu.trap();
          ImGui::TextColored(ui::kErr, "Trap at %06X op %04X: %s", t.addr, t.op, t.reason.c_str());
        }
        ImGui::SeparatorText("Breakpoints");
        ImGui::SetNextItemWidth(90);
        bool add = ImGui::InputTextWithHint("##bp", "PC (hex)", bp_input, sizeof bp_input,
                                            ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if ((ImGui::Button("Add") || add) && bp_input[0]) {
          breakpoints.insert(uint32_t(std::strtoul(bp_input, nullptr, 16)) & 0x3FFFFF);
          bp_input[0] = 0;
        }
        uint32_t remove = 0xFFFFFFFF;
        for (uint32_t bp : breakpoints) {
          ImGui::Text("  %06X", bp);
          ImGui::SameLine();
          ImGui::PushID(int(bp));
          if (ImGui::SmallButton("x")) remove = bp;
          ImGui::PopID();
        }
        if (remove != 0xFFFFFFFF) breakpoints.erase(remove);
        if (!breakpoints.empty()) ImGui::TextDisabled("Breakpoints slow emulation (single-stepping).");
      }
      ImGui::End();
    }

    // Memory.
    if (set.w_mem) {
      ui::place_window(90, 80, 620, 440, bars_top);
      if (ImGui::Begin("Memory", &set.w_mem)) {
        static const char* const kRegions[] = {"Internal SRAM (words 0x0000-0x6FFF)", "I/O registers (0x7000-0x7FFF)",
                                               "SDRAM (8M words)", "CPU address space (22-bit, banked)",
                                               "NAND image (bytes)"};
        ImGui::SetNextItemWidth(300);
        if (ImGui::Combo("Region", &mem_region, kRegions, 5)) mem_edit = -1;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(100);
        if (ImGui::InputScalar("Address##goto", ImGuiDataType_U32, &mem_goto, nullptr, nullptr, "%X",
                               ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue))
          mem_goto_pending = true;
        ImGui::SameLine();
        if (ImGui::Button("Go")) mem_goto_pending = true;
        const bool bytes = mem_region == 4;
        size_t size = 0;
        uint32_t base = 0;
        switch (mem_region) {
          case 0: size = 0x7000; break;
          case 1: size = 0x1000; base = 0x7000; break;
          case 2: size = m.sdram.words().size(); break;
          case 3: size = 0x400000; break;
          case 4: size = NandTc58bvg0s3::kImageSize; break;
        }
        auto read = [&](size_t i) -> unsigned {
          switch (mem_region) {
            case 0: return m.soc.sram().words()[i];
            case 1: return io_value(uint16_t(0x7000 + i));
            case 2: return m.sdram.words()[i];
            case 3: {
              const uint32_t a = uint32_t(i);
              if (a >= 0x7000 && a < 0x8000) return io_value(uint16_t(a));  // no read side effects
              return m.soc.bus().cpu_read(a);
            }
            default: return m.nand.image()[i];
          }
        };
        auto write = [&](size_t i, unsigned v) {
          switch (mem_region) {
            case 0: m.soc.sram().words()[i] = uint16_t(v); break;
            case 1:
              if (io_writes) m.soc.bus().write(0x7000 + uint32_t(i), uint16_t(v));
              else note("I/O writes are off (Settings -> Debug)");
              break;
            case 2: m.sdram.words()[i] = uint16_t(v); break;
            case 3:
              if (i >= 0x7000 && i < 0x8000 && !io_writes) note("I/O writes are off (Settings -> Debug)");
              else m.soc.bus().cpu_write(uint32_t(i), uint16_t(v));
              break;
            default: m.nand.image()[i] = uint8_t(v); break;
          }
        };
        ui::hint("Double-click a value to edit (hex, Enter). Values update live.");
        const int cols = bytes ? 16 : 8;
        const size_t rows = (size + size_t(cols) - 1) / size_t(cols);
        ImGui::BeginChild("##mem", ImVec2(0, 0), ImGuiChildFlags_Borders);
        ui::Mono mem_mono;
        const float line_h = ImGui::GetTextLineHeightWithSpacing();
        if (mem_goto_pending) {
          const size_t want = size_t(mem_goto) - (mem_region == 1 && mem_goto >= 0x7000 ? 0x7000 : 0);
          const size_t idx = std::min(size - 1, want);
          ImGui::SetScrollY(float(idx / size_t(cols)) * line_h);
          mem_goto_pending = false;
        }
        ImGuiListClipper clip;
        clip.Begin(int(std::min<size_t>(rows, 0x7FFFFFFF)), line_h);
        while (clip.Step()) {
          for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            const size_t row0 = size_t(r) * size_t(cols);
            ImGui::Text("%07zX:", base + row0);
            for (int c = 0; c < cols; ++c) {
              const size_t i = row0 + size_t(c);
              if (i >= size) break;
              ImGui::SameLine();
              ImGui::PushID(int(i & 0x7FFFFFFF));
              if (mem_edit == int(i)) {
                ImGui::SetNextItemWidth(bytes ? 24 : 40);
                ImGui::SetKeyboardFocusHere();
                if (ImGui::InputText("##e", mem_edit_buf, sizeof mem_edit_buf,
                                     ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
                  write(i, unsigned(std::strtoul(mem_edit_buf, nullptr, 16)));
                  mem_edit = -1;
                } else if (ImGui::IsItemDeactivated()) {
                  mem_edit = -1;
                }
              } else {
                const unsigned v = read(i);
                ImGui::Text(bytes ? "%02X" : "%04X", v);
                if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
                  mem_edit = int(i);
                  std::snprintf(mem_edit_buf, sizeof mem_edit_buf, bytes ? "%02X" : "%04X", v);
                }
              }
              ImGui::PopID();
            }
          }
        }
        ImGui::EndChild();
      }
      ImGui::End();
    }

    // I/O registers.
    if (set.w_io) {
      ui::place_window(120, 110, 520, 420, bars_top);
      if (ImGui::Begin("I/O Registers", &set.w_io)) {
        ImGui::SetNextItemWidth(160);
        ImGui::InputTextWithHint("##iof", "filter (name or address)", io_filter, sizeof io_filter);
        ImGui::SameLine();
        ImGui::Checkbox("named only", &io_named_only);
        ImGui::SameLine();
        ImGui::Checkbox("allow writes", &io_writes);
        ImGui::TextDisabled("Latched values (no read side effects). Names: GPL162004A doc, * = GPL162002A sibling.");
        ui::Mono io_mono;
        if (ImGui::BeginTable("##io", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV)) {
          ImGui::TableSetupColumn("Addr", ImGuiTableColumnFlags_WidthFixed, 50);
          ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 70);
          ImGui::TableSetupColumn("Name");
          ImGui::TableSetupScrollFreeze(0, 1);
          ImGui::TableHeadersRow();
          const std::string filt = io_filter;
          std::vector<uint16_t> all;
          if (!io_named_only)
            for (uint32_t a = 0x7000; a < 0x8000; ++a) all.push_back(uint16_t(a));
          for (uint16_t a : io_named_only ? io_named : all) {
            const GplRegInfo* ri = io_named_only ? gpl_reg_info(a) : gpl_reg_info(a);
            const uint16_t v = io_value(a);
            if (!io_named_only && !ri && !v) continue;
            char as[8];
            std::snprintf(as, sizeof as, "%04X", a);
            if (!filt.empty()) {
              std::string hay = std::string(as) + " " + (ri ? ri->name : "");
              std::string lf = filt, lh = hay;
              std::transform(lf.begin(), lf.end(), lf.begin(), ::tolower);
              std::transform(lh.begin(), lh.end(), lh.begin(), ::tolower);
              if (lh.find(lf) == std::string::npos) continue;
            }
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(as);
            ImGui::TableNextColumn();
            ImGui::PushID(int(a));
            uint16_t nv = v;
            ImGui::SetNextItemWidth(-1);
            if (ImGui::InputScalar("##v", ImGuiDataType_U16, &nv, nullptr, nullptr, "%04X",
                                   ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
              if (io_writes) m.soc.bus().write(a, nv);
              else note("I/O writes are off (tick 'allow writes')");
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            if (ri) {
              ImGui::Text("%s%s", ri->name, ri->src == 2 ? "*" : "");
              if (ImGui::IsItemHovered() && ri->desc && *ri->desc) ImGui::SetTooltip("%s", ri->desc);
            }
          }
          ImGui::EndTable();
        }
      }
      ImGui::End();
    }

    // Firmware state.
    if (set.w_state) {
      ui::place_window(ImGui::GetMainViewport()->Size.x - 500, 40, 480, 520, bars_top);
      if (ImGui::Begin("Firmware State", &set.w_state)) {
        ui::hint("Firmware variables found by disassembly (see emu/README.md).");
        const uint16_t mode = ram(0x53FC);
        const uint32_t rtc = uint32_t(ram(0x549E)) | uint32_t(ram(0x549F)) << 16;
        const uint32_t last = uint32_t(ram(0x4F77)) | uint32_t(ram(0x4F78)) << 16;
        ImGui::SeparatorText("Firmware");
        if (ui::begin_props("##fw")) {
          ui::prop("Mode (0x53FC)", "%u  %s", mode, mode_name(mode));
          ui::prop("App state (0x4370)", "%u  %s", ram(0x4370), app_state_name(ram(0x4370)));
          ui::prop("Personality (0x4FDF)", "%u  %s", ram(0x4FDF), FurbyMachine::personality_name(ram(0x4FDF)));
          ui::prop("RTC (0x549E)", "%.1f s", rtc / 2.0);
          if (mode == 3) ui::prop("Inactivity", "%.1f of 60 s, then sleep", rtc >= last ? (rtc - last) / 2.0 : 0.0);
          if (set.detect_glitch) {
            if (glitch_rep.stage == GlitchReport::None)
              ui::prop("Static glitch", "none%s", glitch_rep.map_entries_bad >= 0 ? " (flash map checked)" : "");
            else
              ui::prop_c(ui::kErr, "Static glitch", "%s", GlitchReport::stage_name(glitch_rep.stage));
            ui::prop("Decoder header", "rate word %04X, %u words/frame", glitch_rep.clip_rate, glitch_rep.frame_words);
          }
          if (const auto v = m.vis_guard(); v.present)
            ui::prop_c(ui::kOk, "No-visual-glitch patch", "v%u: %u bad rates (last %04X), %u bad lengths (last %u)",
                       v.version, v.rate_fixes, v.last_rate, v.len_fixes, v.last_len);
          if (const auto g = m.sg_guard(); g.present)
            ui::prop_c(g.error ? ui::kErr : ui::kOk, "Static glitch guard", "v%u: %s, %u + %u corrected, last %08X", g.version,
                       g.error == 2 ? "SG-02 halted" : g.error == 1 ? "SG-01" : "ok", g.fixes, g.guard_fixes, g.last_ptr);
          ui::end_props();
        }
        ImGui::SeparatorText("Hardware");
        if (ui::begin_props("##hw")) {
          if (m.powered_off()) ui::prop_c(ui::kWarn, "Power", "off (nRF request 0D)");
          else ui::prop("Power", "on");
          ui::prop("Eye backlight (IOB13)", "%s", m.backlight() ? "on" : "off");
          ui::prop("Fade (0x7030)", "%02X", io_value(0x7030) & 0xFF);
          ui::prop("Sleep mask", "%s (detect pin IOE15 %s)", FurbyMachine::sleep_mask_name(m.sleep_mask()),
                   (m.gpio.pins(4) & 0x8000) ? "high" : "low");
          ui::prop("Mask readings A / B", "%04X / %04X", ram(0x5A76), ram(0x5A77));
          ui::prop("Accelerometer", "%s%s", kOrient[orient].name, shake ? " + shake" : "");
          {
            const double pos = m.daughter.motor_position();
            ui::prop("Cam motor", "position %.1f%s, target %d (speed %d), %llu moves", pos,
                     m.daughter.motor_moving() ? " moving" : "", m.daughter.motor_target(), m.daughter.motor_speed(),
                     (unsigned long long)m.daughter.motor_moves);
          }
          const uint16_t ioa = m.gpio.pins(0), iob = m.gpio.pins(1);
          ui::prop("Sensors", "antenna %c%c%c%c  tongue %c  tail %c  contact %c", (ioa & 0x100) ? '-' : '1',
                   (ioa & 0x200) ? '-' : '2', (ioa & 0x400) ? '-' : '3', (ioa & 0x800) ? '-' : '4',
                   (ioa & 0x1000) ? '-' : 'X', (ioa & 0x2000) ? '-' : 'X', (iob & 0x4000) ? 'X' : '-');
          const uint8_t c = m.daughter.caps, seen = uint8_t(ram(0x4E86));
          ui::prop("Touch pads", "head %c  tummy %c  left %c  right %c", (c & 1) ? 'X' : '-', (c & 2) ? 'X' : '-',
                   (c & 4) ? 'X' : '-', (c & 8) ? 'X' : '-');
          ui::prop("Touch pads (firmware)", "read %X, %llu polls", seen, (unsigned long long)m.daughter.transactions[0xC0]);
          ui::end_props();
        }
        ImGui::SeparatorText("Links");
        if (ui::begin_props("##links")) {
          ui::prop("BLE app link", "%s, ID from nRF %s", ram(0x531C) ? "connected flag set" : "idle",
                   ram(0x534C) ? "received" : "not yet");
          ui::prop("nRF packets", "%llu to GP, %zu from GP", (unsigned long long)m.nrf.packets_delivered,
                   m.nrf.gp_packets.size());
          ui::prop("DAC", "%.0f Hz, %llu words played", m.dac.service_hz(), (unsigned long long)m.dac.words_played);
          ui::prop("Eye frames", "IOC5 %llu, IOC9 %llu", (unsigned long long)m.eye_commits[0],
                   (unsigned long long)m.eye_commits[1]);
          ui::prop("CPU", "PC %06X, %llu cycles", m.soc.cpu().pc22(), (unsigned long long)m.elapsed);
          ui::end_props();
        }
      }
      ImGui::End();
    }

    // Fun: controlled glitches (fun_glitch.h) and the real static glitch, in one window.
    if (set.w_fun) {
      ui::place_window(std::max(12.0f, ImGui::GetMainViewport()->Size.x - 440), 12, 420,
                       std::min(560.0f, ImGui::GetMainViewport()->Size.y - bars_top - status_h - 24), bars_top);
      if (ImGui::Begin("Fun", &set.w_fun)) {
        ui::keep_in_view(bars_top, status_h);
        const float full = ImGui::GetContentRegionAvail().x;
        // A row of mode buttons, one lit; returns the clicked one or -1.
        auto segmented = [&](const char* id, const char* const* names, int n, int cur) {
          int clicked = -1;
          ImGui::PushID(id);
          const float sp = 2, w = (ImGui::GetContentRegionAvail().x - sp * (n - 1)) / n;
          for (int i = 0; i < n; ++i) {
            if (i) ImGui::SameLine(0, sp);
            if (ui::toggle_button(names[i], cur == i, ImVec2(w, 0))) clicked = i;
          }
          ImGui::PopID();
          return clicked;
        };
        auto full_slider = [&](const char* id, int* v, int lo, int hi, const char* fmt) {
          ImGui::SetNextItemWidth(-FLT_MIN);
          return ImGui::SliderInt(id, v, lo, hi, fmt, ImGuiSliderFlags_NoInput);
        };

        // Summary: what is on right now.
        {
          bool any = false;
          if (fun.visual_mode != fun::FunGlitch::Off) {
            ui::pill((std::string("Eyes: ") + kFunVisShort[fun.visual_mode]).c_str(), ui::kWarn);
            ImGui::SameLine();
            any = true;
          }
          if (fun.audio_mode != fun::FunGlitch::AudioOff) {
            ui::pill((std::string("Sound: ") + kFunAudShort[fun.audio_mode]).c_str(), ui::kWarn);
            ImGui::SameLine();
            any = true;
          }
          if (fun.nand_edits()) {
            ui::pill(("NAND x" + std::to_string(fun.nand_edits())).c_str(), ui::kErr);
            ImGui::SameLine();
            any = true;
          }
          if (fun.firmware_edits()) {
            ui::pill(("Firmware x" + std::to_string(fun.firmware_edits())).c_str(), ui::kErr);
            ImGui::SameLine();
            any = true;
          }
          if (glitch_stage != GlitchReport::None) {
            ui::pill("Static glitch", ui::kErr);
            ImGui::SameLine();
            any = true;
          }
          if (!any) {
            ui::pill("Clean", ui::kOk);
            ImGui::SameLine();
          }
          const char* stop = "Stop Effects";
          const float bw = ImGui::CalcTextSize(stop).x + ImGui::GetStyle().FramePadding.x * 2;
          const float x = ImGui::GetWindowContentRegionMax().x - bw;
          if (x > ImGui::GetCursorPosX()) ImGui::SetCursorPosX(x);
          else ImGui::NewLine();
          ImGui::BeginDisabled(!fun_active());
          if (ImGui::Button(stop)) fun_stop_all();
          ImGui::EndDisabled();
        }
        ImGui::Spacing();

        if (ImGui::BeginTabBar("##funtabs")) {
          // ---- Effects: the toy works normally, only what you see and hear is damaged ----
          if (ImGui::BeginTabItem("Effects")) {
            ImGui::SeparatorText("Eyes");
            int c = segmented("eyes", kFunVisShort, 4, fun.visual_mode);
            if (c >= 0) fun.visual_mode = c;
            if (fun.visual_mode) ui::hint("%s", kFunVisHelp[fun.visual_mode]);
            ImGui::BeginDisabled(fun.visual_mode == fun::FunGlitch::Off);
            full_slider("##eyelevel", &fun.visual_level, 1, 10, "Level %d");
            ImGui::EndDisabled();

            ImGui::SeparatorText("Sound");
            c = segmented("sound", kFunAudShort, 5, fun.audio_mode);
            if (c >= 0) fun.audio_mode = c;
            if (fun.audio_mode) ui::hint("%s", kFunAudHelp[fun.audio_mode]);
            ImGui::BeginDisabled(fun.audio_mode == fun::FunGlitch::AudioOff);
            full_slider("##soundlevel", &fun.audio_level, 1, 10, "Level %d");
            ImGui::EndDisabled();
            ImGui::BeginDisabled(fun.audio_mode != fun::FunGlitch::JunkDecode && fun.audio_mode != fun::FunGlitch::AudioAll);
            full_slider("##harsh", &fun.junk_harshness, 1, 10, "Junk Harshness %d");
            ImGui::EndDisabled();
            ImGui::EndTabItem();
          }

          // ---- Corrupters: real damage to the flash or the running firmware ----
          if (ImGui::BeginTabItem("Corrupters")) {
            const float half = (full - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            const bool on = !m.powered_off();
            ImGui::SeparatorText("NAND (files in the flash)");
            ui::help_marker("Survives a normal reboot. Undo it, or reboot with fresh NAND.");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::Combo("##nandtarget", &nand_target, kFunNandTarget, 3);
            full_slider("##nandlen", &nand_len_log2, 4, 22, ("Length " + size_label(size_t(1) << nand_len_log2)).c_str());
            ImGui::BeginDisabled(!on);
            if (ui::danger_button("Corrupt NAND", ImVec2(half, 0))) fun_corrupt_nand();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(fun.nand_edits() == 0);
            if (ImGui::Button(("Undo Last (" + std::to_string(fun.nand_edits()) + ")##nand").c_str(), ImVec2(half, 0)))
              fun_undo_nand();
            ImGui::EndDisabled();

            ImGui::SeparatorText("Firmware (the running code)");
            ui::help_marker("Cleared by a reboot.");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::Combo("##fwregion", &fw_region, kFunFwRegion, 3);
            full_slider("##fwlen", &fw_len_log2, 1, 18, ("Size " + size_label(size_t(1) << fw_len_log2)).c_str());
            ImGui::BeginDisabled(!on);
            if (ui::danger_button("Corrupt Firmware", ImVec2(half, 0))) fun_corrupt_fw();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(fun.firmware_edits() == 0 || trapped);
            if (ImGui::Button(("Undo Last (" + std::to_string(fun.firmware_edits()) + ")##fw").c_str(), ImVec2(half, 0)))
              fun_undo_fw();
            ImGui::EndDisabled();
            if (trapped) ImGui::TextColored(ui::kErr, "CPU stopped. Reboot (%s).", kbl(keys::Act::Reboot));

            ImGui::SeparatorText("History");
            if (fun_log.empty()) {
              ui::hint("Empty.");
            } else {
              if (ImGui::SmallButton("Clear")) fun_log.clear();
              if (ImGui::BeginChild("##funlog", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
                for (const FunLogEntry& e : fun_log) {
                  ImGui::TextDisabled("%7.1f s", e.t);
                  ImGui::SameLine();
                  ImGui::PushStyleColor(ImGuiCol_Text, e.level >= 3 ? ui::kWarn : ui::kText);
                  ImGui::TextWrapped("%s", e.text.c_str());
                  ImGui::PopStyleColor();
                }
              }
              ImGui::EndChild();
            }
            ImGui::EndTabItem();
          }

          // ---- Static glitch: the real thing, forced, watched and repaired ----
          if (ImGui::BeginTabItem("Static Glitch")) {
            if (ui::begin_props("##sgstate", 120)) {
              if (glitch_stage == GlitchReport::None) ui::prop_c(ui::kOk, "Monitor", "healthy");
              else ui::prop_c(ui::kErr, "Monitor", "%s", GlitchReport::stage_name(GlitchReport::Stage(glitch_stage)));
              ui::prop("Snapshot", "%s", glitch_mon.has_snapshot() ? "taken" : "none");
              if (forcer.busy() || forcer.state() != StaticGlitchForcer::State::Idle)
                ui::prop_c(forcer.state() == StaticGlitchForcer::State::Failed ? ui::kErr : ui::kText, "Forcer", "%s",
                           forcer.status().c_str());
              if (stabiliser.busy() || stabiliser.state() != StaticGlitchStabiliser::State::Idle)
                ui::prop_c(stabiliser.state() == StaticGlitchStabiliser::State::Failed ? ui::kErr : ui::kText,
                           "Stabiliser", "%s", stabiliser.status().c_str());
              ui::end_props();
            }

            ImGui::SeparatorText("Force");
            ui::help_marker("App command 13 00 21 00 00 N.");
            static const char* const kWhat[] = {"eye static possible", "bluefluff: hard crash on a real Furby",
                                                "eye static possible", "plays \"ten\", then garbled audio"};
            const float half = (full - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            ImGui::BeginDisabled(forcer.busy() || m.powered_off());
            for (size_t i = 0; i < 4; ++i) {
              const unsigned n = StaticGlitchForcer::kSpecifics[i];
              char label[32];
              std::snprintf(label, sizeof label, "Name %u (%02X)", n, n);
              if (i % 2) ImGui::SameLine();
              if (ImGui::Button(label, ImVec2(half, 0))) fun_force(n, force_direct, false);
              ImGui::SetItemTooltip("%s", kWhat[i]);
            }
            ImGui::Checkbox("Write the pointer directly", &force_direct);
            ImGui::SetItemTooltip("Skip the app command.");
            if (ui::danger_button("Visual Static (Eyes)", ImVec2(-FLT_MIN, 0))) fun_force(157, true, true);
            ImGui::EndDisabled();

            ImGui::SeparatorText("Repair");
            const bool can_fix = glitch_stage != GlitchReport::None && !stabiliser.busy() && glitch_mon.has_snapshot();
            ImGui::BeginDisabled(!can_fix);
            if (can_fix ? ui::primary_button("Stabilise Firmware", ImVec2(half, 0))
                        : ImGui::Button("Stabilise Firmware", ImVec2(half, 0)))
              stabilise();
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Repair without rebooting.");
            ImGui::SameLine();
            if (ImGui::Button("Reboot", ImVec2(half, 0))) reboot(true);
            ImGui::SetItemTooltip("Restart, keeping the NAND (%s)", kbl(keys::Act::Reboot));
            ImGui::EndTabItem();
          }
          ImGui::EndTabBar();
        }
      }
      ImGui::End();
    }

    // Keys.
    if (set.w_keys) {
      ui::place_window(200, 30, 470, 400, bars_top);
      if (ImGui::Begin("Keyboard Shortcuts", &set.w_keys)) {
        if (set.game_controls)
          ImGui::TextColored(ui::kInfo, "Game controls are on (%s): the game keys replace the keys they share.",
                             kbl(keys::Act::GameControls));
        const char* group = "";
        bool open = false;
        for (size_t i = 0; i < size_t(keys::Act::Count); ++i) {
          const keys::Act a = keys::Act(i);
          const keys::Info& in = keys::info(a);
          if (std::strcmp(group, in.group) != 0) {
            if (open) ImGui::EndTable();
            group = in.group;
            ImGui::SeparatorText(group);
            open = ImGui::BeginTable(group, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit);
            if (open) {
              ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed, 130);
              ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            }
          }
          if (!open) continue;
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          const std::string k = kb.label(a);
          if (k.empty()) ImGui::TextDisabled("(none)");
          else ImGui::TextColored(ui::kAccentHi, "%s", k.c_str());
          ImGui::TableNextColumn();
          ImGui::TextUnformatted(in.label);
        }
        if (open) ImGui::EndTable();
        ImGui::Spacing();
        ui::hint("Keys work when no text field has focus. Change them in Settings -> Keys.");
        if (ImGui::Button("Edit Keys...")) {
          set.w_settings = true;
          open_keys_tab = true;
        }
      }
      ImGui::End();
    }

    // Open ROM pack (ImGui has no file dialog: path box; drag and drop also works).
    if (open_pack_popup) {
      ImGui::OpenPopup("Open ROM pack");
      open_pack_popup = false;
    }
    ImGui::SetNextWindowSize(ImVec2(560, 0), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Open ROM pack", nullptr, ImGuiWindowFlags_NoSavedSettings)) {
      ImGui::TextWrapped("Path of a Furby ROM pack (.fcrom; make one with: furbyemu pack OUT.fcrom --nand ... "
                         "--spi-from-image ... --rom ...). The emulator reboots with it.");
      ImGui::SetNextItemWidth(-1);
      const bool enter = ImGui::InputText("##pack", pack_input, sizeof pack_input, ImGuiInputTextFlags_EnterReturnsTrue);
      if (ui::primary_button("Open", ImVec2(120, 0)) || enter) {
        load_pack(pack_input);
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }

    // About.
    if (open_about) {
      ImGui::OpenPopup("About furbulator");
      open_about = false;
    }
    ImGui::SetNextWindowSize(ImVec2(440, 0), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("About furbulator", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize)) {
      ImGui::TextColored(ui::kAccentHi, "furbulator");
      ImGui::SameLine();
      ImGui::TextDisabled("Furby Connect emulator");
      ImGui::Spacing();
      ImGui::TextWrapped("Runs the Furby Connect firmware on an emulated GeneralPlus GPL162004A with its NAND, "
                         "boot flash, eye displays, sound, sensors and Bluetooth link.");
      ImGui::Spacing();
      if (ui::begin_props("##about", 110)) {
        ui::prop("ROM", "%s", cfg.pack_path.empty() ? "separate dump files" : cfg.pack_path.c_str());
        ui::prop("Boot", "%s", set.hle_boot ? "high-level (no internal ROM)" : "through the internal ROM");
        ui::prop("Dear ImGui", "%s", IMGUI_VERSION);
        SDL_version sv;
        SDL_GetVersion(&sv);
        ui::prop("SDL", "%u.%u.%u (%s)", sv.major, sv.minor, sv.patch, SDL_GetCurrentVideoDriver());
        ui::prop("Settings", "%s", settings_file.empty() ? "not saved" : settings_file.c_str());
        ui::end_props();
      }
      ImGui::Spacing();
      if (ui::primary_button("Close", ImVec2(120, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }

    // Static glitch: confirmation before sending.
    if (open_glitch_confirm) {
      ImGui::OpenPopup("Static glitch warning");
      open_glitch_confirm = false;
    }
    ImGui::SetNextWindowSize(ImVec2(520, 0), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Static glitch warning", nullptr, ImGuiWindowFlags_NoSavedSettings)) {
      ImGui::TextColored(ui::kWarn, "%s will trigger the static glitch.", hex_bytes(pending_glitch).c_str());
      ImGui::Separator();
      ImGui::TextWrapped(
          "Input 33 (names) has %s; specific %u is past them. The firmware does not range-check this input: it plays "
          "the wrong sound clip and then loops on a junk sequence pointer, so the Furby behaves unexpectedly until it "
          "is rebooted: garbled audio, no further actions, and for some values (129, 157 seen) static on the eyes. "
          "On a real Furby, bluefluff reports 131 as a hard crash and fans report bricked toys; in the emulator it is "
          "harmless and R reboots.",
          "129 entries (0-128)", pending_glitch.size() >= 6 ? unsigned(pending_glitch[5]) : 0u);
      ImGui::Spacing();
      bool dont = !set.warn_glitch;
      ImGui::Checkbox("Don't warn again (Settings -> Debug)", &dont);
      set.warn_glitch = !dont;
      if (ImGui::Button("Send anyway", ImVec2(140, 0))) {
        send_ble(pending_glitch, false);
        pending_glitch.clear();
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Cancel", ImVec2(140, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        pending_glitch.clear();
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }
    // Static glitch: outcome notice.
    if (show_glitch_notice) {
      const ImGuiViewport* vp = ImGui::GetMainViewport();
      ImGui::SetNextWindowPos(ImVec2(vp->Pos.x + vp->Size.x * 0.5f, vp->Pos.y + vp->Size.y * 0.5f), ImGuiCond_Appearing,
                              ImVec2(0.5f, 0.5f));
      ImGui::SetNextWindowSizeConstraints(ImVec2(560, 0), ImVec2(560, FLT_MAX));
      if (ImGui::Begin("Static glitch detected", &show_glitch_notice,
                       ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ui::kErr, "%s", GlitchReport::stage_name(GlitchReport::Stage(glitch_stage)));
        ImGui::SameLine();
        ImGui::TextDisabled("first seen at %.2f s", glitch_at);
        ImGui::TextWrapped("%s", glitch_rep.summary().c_str());
        ImGui::Spacing();
        for (const auto& d : glitch_rep.details()) {
          ImGui::Bullet();
          ImGui::TextWrapped("%s", d.c_str());
        }
        ImGui::Spacing();
        ui::hint(glitch_stage >= GlitchReport::DecoderOverflow
                     ? "A junk sound clip overran the speech decoder's buffer into the flash translation table, so "
                       "every file read now comes from the wrong place (bonus/static-glitch.md, 6.3). A reboot rebuilds "
                       "the table from the flash."
                     : "The sequence player is running a junk script; actions stay jammed until a reboot.");
        const bool fresh = glitch_rep.flash_writes_after_destroyed > 0;
        if (fresh) ImGui::TextColored(ui::kWarn, "The flash was written after the table broke: reboot with a fresh NAND.");
        if (ui::primary_button(fresh ? "Reboot, Fresh NAND" : "Reboot Now", ImVec2(160, 0))) {
          show_glitch_notice = false;
          reboot(!fresh);
        }
        ImGui::SameLine();
        ImGui::SameLine();
        ImGui::BeginDisabled(!glitch_mon.has_snapshot() || stabiliser.busy());
        if (ImGui::Button("Stabilise (No Reboot)", ImVec2(180, 0))) stabilise();
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Restore the overwritten RAM from the last healthy snapshot and let the firmware stop\n"
                              "its own junk sequence, without resetting anything.");
        ImGui::SameLine();
        if (ImGui::Button("Keep Running", ImVec2(140, 0))) show_glitch_notice = false;
      }
      ImGui::End();
    }

    ImGui::Render();

    // Screen area: below the menu bar, above the status bar, aspect kept.
    int ww, wh;
    SDL_GetRendererOutputSize(ren, &ww, &wh);
    SDL_SetRenderDrawColor(ren, 22, 24, 29, 255);
    SDL_RenderClear(ren);
    const float sx = io.DisplayFramebufferScale.x, sy = io.DisplayFramebufferScale.y;
    const int top = int(bars_top * sy), bottom = int(status_h * sy);
    const int aw = ww, ah = std::max(1, wh - top - bottom);
    const double ar = double(img_w) / double(img_h);
    int dw = aw, dh = int(aw / ar);
    if (dh > ah) {
      dh = ah;
      dw = int(ah * ar);
    }
    const SDL_Rect dst{(aw - dw) / 2, top + (ah - dh) / 2, dw, dh};
    SDL_RenderCopy(ren, tex, nullptr, &dst);
    if (!set.full_view && (m.eye_commits[0] + m.eye_commits[1]) == 0 && !m.powered_off()) {
      const double frac = std::min(1.0, m.seconds() / 3.0);  // boot progress until the first frame
      const SDL_Rect frame{dst.x + dw / 8, dst.y + dh / 2 - 6, dw * 3 / 4, 12};
      const SDL_Rect bar{frame.x + 2, frame.y + 2, int((frame.w - 4) * frac), 8};
      SDL_SetRenderDrawColor(ren, 52, 56, 66, 255);
      SDL_RenderDrawRect(ren, &frame);
      SDL_SetRenderDrawColor(ren, 91, 141, 239, 255);
      SDL_RenderFillRect(ren, &bar);
    }
    (void)sx;
    ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), ren);
    if (quit_after > 0 && m.seconds() >= quit_after) running = false;
    if (!running && !gui_shot.empty()) {  // read back the finished frame before presenting
      std::vector<uint32_t> win_px(size_t(ww) * size_t(wh));
      if (SDL_RenderReadPixels(ren, nullptr, SDL_PIXELFORMAT_ARGB8888, win_px.data(), ww * 4) == 0)
        std::printf("%s -> %s\n",
                    GplSpriteRenderer::write_ppm(gui_shot, win_px, unsigned(ww), unsigned(wh)) ? "window saved"
                                                                                              : "could not save window",
                    gui_shot.c_str());
    }
    SDL_RenderPresent(ren);

    if (shot_every > 0 && m.seconds() >= next_shot) {
      char nm[512];
      std::snprintf(nm, sizeof nm, "%s_%07.2fs.ppm", shot_prefix.c_str(), m.seconds());
      GplSpriteRenderer::write_ppm(nm, img, img_w, img_h);
      next_shot += shot_every;
    }
    if (quit_after > 0 && m.seconds() >= quit_after) running = false;
    if (set.realtime && !paused && m.seconds() >= wall_emulated) SDL_Delay(1);
  }

  const double wall = std::chrono::duration<double>(clock::now() - t0).count();
  std::printf("emulated %.2f s in %.2f s wall (%.0f%% of real time); %llu renders, %.1f ms each\n", m.seconds(), wall,
              100.0 * m.seconds() / wall, (unsigned long long)renders, renders ? 1000.0 * render_s / double(renders) : 0.0);
  if (rs_ratio_n)
    std::printf("sound: average resampling ratio %.3f, %llu chunks dropped after stalls\n", rs_ratio_sum / double(rs_ratio_n),
                (unsigned long long)rs_dropped);
  if (!shot.empty() && !img.empty())
    std::printf("%s -> %s\n", GplSpriteRenderer::write_ppm(shot, img, img_w, img_h) ? "view saved" : "could not save view",
                shot.c_str());
  set.keys = kb.save();
  if (!settings_file.empty()) save_settings(settings_file, set);
  ImGui_ImplSDLRenderer2_Shutdown();
  ImGui_ImplSDL2_Shutdown();
  ImGui::DestroyContext();
  if (out_dev) SDL_CloseAudioDevice(out_dev);
  if (in_dev) SDL_CloseAudioDevice(in_dev);
  if (tex) SDL_DestroyTexture(tex);
  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
  return 0;
}
