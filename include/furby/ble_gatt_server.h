// Real Bluetooth LE for the emulated Furby: a GATT server on the host's Bluetooth adapter, so the
// official app, bluefluff or the furby-web-bluetooth page can connect to the emulator as if it were a
// Furby Connect.
//
// Three backends, picked at build time (available() is true only for the ones that were built):
//   * Linux, BlueZ over D-Bus via GIO (FURBULATOR_HAVE_BLUEZ).
//   * Windows 10 1703+ through the Windows Runtime's GATT server (FURBULATOR_HAVE_WINRT,
//     Windows.Devices.Bluetooth.GenericAttributeProfile's GattServiceProvider).
//   * macOS 11+ through CoreBluetooth's CBPeripheralManager (FURBULATOR_HAVE_IOS_BLUETOOTH).
// The three speak the same API: start() blocks until advertising (or fails), drain() hands over the
// client's writes, notify() sends GeneralPlusListen / NordicListen values.
//
// What it exposes (bluefluff doc/bluetooth.md): the "Fluff" service dab91435-... with
// GeneralPlusListen (read/notify), GeneralPlusWrite (read/write), NordicListen (read/notify),
// NordicWrite (read/write), F2FListen/F2FWrite, RSSIListen and FileWrite (write, also without
// response), advertised with the local name "Furby" and the Fluff service UUID (both clients in the
// dataset look for the name "Furby"). Generic Access / Device Information come from the system's
// stack itself; the Nordic DFU service is not exposed.
//
// Threading: the server runs on a background thread of its own (a GLib main loop on Linux, a Windows
// Runtime apartment on Windows, a CoreBluetooth queue on macOS). Writes from the client are queued;
// the emulator thread collects them with drain() and passes them on (GeneralPlusWrite ->
// NordicSpiLink::queue_app_write, FileWrite -> queue_file_data, NordicWrite -> NordicBridge). The
// emulator thread sends notifications with notify(); they are delivered from the server's thread.
//
// Needs a controller that supports the LE peripheral role: on Windows the Bluetooth adapter must have
// it (BluetoothAdapter::IsPeripheralRoleSupported); on macOS any Mac with Bluetooth LE does.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace furby::ble {

inline constexpr const char* kDefaultAdapter = "hci0";  // Linux's BlueZ name for the first adapter

class GattServer {
 public:
  enum class Char { GeneralPlusListen, GeneralPlusWrite, NordicListen, NordicWrite, F2FListen, F2FWrite, RSSIListen, FileWrite };
  struct Event {
    enum Kind { Write, Subscribed, Unsubscribed } kind;
    Char ch;
    std::vector<uint8_t> data;
  };

  GattServer();
  ~GattServer();
  GattServer(const GattServer&) = delete;
  GattServer& operator=(const GattServer&) = delete;

  static bool available();  // true when this build has a backend (Linux + GIO, Windows, macOS)
  static const char* backend();  // "BlueZ", "Windows", "macOS" or "none"
  // adapter: Linux "hci0" ("" = the first adapter); Windows and macOS ignore it. name: the
  // advertised local name ("Furby"). Blocks until registered and advertising, or failed (a few
  // seconds; on Windows the first run may ask permission to turn Bluetooth on, see below).
  bool start(const std::string& adapter, const std::string& name, std::string* err);
  void stop();
  bool running() const;
  std::string status() const;  // e.g. "advertising as \"Furby\" on hci0 (00:AA:...), 1 subscription"

  // A client asked for a read (Windows only: the platform wants an answer for every Read). The
  // server calls back on its own thread with the characteristic and its current value; leave it
  // unset to serve the last notified value.
  std::function<void(Char ch, std::vector<uint8_t>* value)> on_read;

  std::vector<Event> drain();                               // client writes since the last call
  void notify(Char ch, const std::vector<uint8_t>& value);  // GeneralPlusListen / NordicListen ...

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

const char* char_name(GattServer::Char c);

}  // namespace furby::ble
