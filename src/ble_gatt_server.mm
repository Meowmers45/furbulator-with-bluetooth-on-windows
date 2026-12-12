#include "furby/ble_gatt_server.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#ifdef FURBULATOR_HAVE_BLUEZ
#include <gio/gio.h>
#endif

#ifdef FURBULATOR_HAVE_WINRT
#include <windows.h>  // before the Windows Runtime headers, which expect it (CMake defines NOMINMAX/MSVC: see there)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
// init_apartment() and hresult_error come with the Windows SDK's own C++/WinRT headers (the nuget cppwinrt
// package, and winrt/roapi.h with it, is not needed).
#include <winrt/base.h>
#endif

#ifdef FURBULATOR_HAVE_IOS_BLUETOOTH
#include <Foundation/Foundation.h>
#include <CoreBluetooth/CoreBluetooth.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#endif

namespace furby::ble {

const char* char_name(GattServer::Char c) {
  switch (c) {
    case GattServer::Char::GeneralPlusListen: return "GeneralPlusListen";
    case GattServer::Char::GeneralPlusWrite: return "GeneralPlusWrite";
    case GattServer::Char::NordicListen: return "NordicListen";
    case GattServer::Char::NordicWrite: return "NordicWrite";
    case GattServer::Char::F2FListen: return "F2FListen";
    case GattServer::Char::F2FWrite: return "F2FWrite";
    case GattServer::Char::RSSIListen: return "RSSIListen";
    case GattServer::Char::FileWrite: return "FileWrite";
  }
  return "?";
}

#if defined(FURBULATOR_HAVE_BLUEZ)

// Linux: BlueZ over D-Bus, through GIO (gio-2.0, which the build finds with pkg-config). Since 5.50
// BlueZ takes GATT applications from D-Bus, which is what this is: the Fluff service's objects are
// exported on the system bus with an org.bluez.LEAdvertisement1, and the adapter registers both.
namespace {

constexpr const char* kAppPath = "/org/furbulator/gatt";
constexpr const char* kServicePath = "/org/furbulator/gatt/fluff";
constexpr const char* kAdvPath = "/org/furbulator/advertisement0";
constexpr const char* kFluffService = "dab91435-b5a1-e29c-b041-bcd562613bde";

struct CharDef {
  GattServer::Char id;
  const char* uuid;
  std::vector<const char*> flags;
};
const CharDef kChars[] = {
    {GattServer::Char::GeneralPlusListen, "dab91382-b5a1-e29c-b041-bcd562613bde", {"read", "notify"}},
    {GattServer::Char::GeneralPlusWrite, "dab91383-b5a1-e29c-b041-bcd562613bde", {"read", "write", "write-without-response"}},
    {GattServer::Char::NordicListen, "dab90756-b5a1-e29c-b041-bcd562613bde", {"read", "notify"}},
    {GattServer::Char::NordicWrite, "dab90757-b5a1-e29c-b041-bcd562613bde", {"read", "write", "write-without-response"}},
    {GattServer::Char::F2FListen, "dab91440-b5a1-e29c-b041-bcd562613bde", {"read", "notify"}},
    {GattServer::Char::F2FWrite, "dab91441-b5a1-e29c-b041-bcd562613bde", {"read", "write", "write-without-response"}},
    {GattServer::Char::RSSIListen, "dab90755-b5a1-e29c-b041-bcd562613bde", {"read", "notify"}},
    {GattServer::Char::FileWrite, "dab90758-b5a1-e29c-b041-bcd562613bde", {"read", "write", "write-without-response"}},
};
constexpr size_t kNumChars = sizeof(kChars) / sizeof(kChars[0]);

const char kXml[] =
    "<node>"
    " <interface name='org.freedesktop.DBus.ObjectManager'>"
    "  <method name='GetManagedObjects'><arg type='a{oa{sa{sv}}}' direction='out'/></method>"
    " </interface>"
    " <interface name='org.bluez.GattService1'>"
    "  <property name='UUID' type='s' access='read'/>"
    "  <property name='Primary' type='b' access='read'/>"
    " </interface>"
    " <interface name='org.bluez.GattCharacteristic1'>"
    "  <method name='ReadValue'><arg type='a{sv}' direction='in'/><arg type='ay' direction='out'/></method>"
    "  <method name='WriteValue'><arg type='ay' direction='in'/><arg type='a{sv}' direction='in'/></method>"
    "  <method name='StartNotify'/>"
    "  <method name='StopNotify'/>"
    "  <property name='UUID' type='s' access='read'/>"
    "  <property name='Service' type='o' access='read'/>"
    "  <property name='Flags' type='as' access='read'/>"
    "  <property name='Notifying' type='b' access='read'/>"
    " </interface>"
    " <interface name='org.bluez.LEAdvertisement1'>"
    "  <method name='Release'/>"
    "  <property name='Type' type='s' access='read'/>"
    "  <property name='ServiceUUIDs' type='as' access='read'/>"
    "  <property name='LocalName' type='s' access='read'/>"
    " </interface>"
    "</node>";

std::string char_path(size_t i) { return std::string(kServicePath) + "/char" + std::to_string(i); }

GVariant* bytes_variant(const std::vector<uint8_t>& v) {
  return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, v.data(), v.size(), 1);
}

}  // namespace

struct GattServer::Impl {
  std::string adapter, name, address;
  std::function<void(GattServer::Char, std::vector<uint8_t>*)> on_read;  // GattServer::on_read, copied at start
  std::thread thread;
  GMainContext* ctx = nullptr;
  GMainLoop* loop = nullptr;
  GDBusConnection* bus = nullptr;
  GDBusNodeInfo* node = nullptr;
  std::vector<guint> reg_ids;

  mutable std::mutex mu;
  std::condition_variable cv;
  int pending = 0;          // registrations not answered yet
  std::string error;        // first registration error
  bool started = false, is_running = false;
  bool notifying[kNumChars] = {};
  std::vector<uint8_t> value[kNumChars];
  std::deque<Event> events;
  std::deque<std::pair<size_t, std::vector<uint8_t>>> out;  // notifications to send

  size_t index(Char c) const {
    for (size_t i = 0; i < kNumChars; ++i)
      if (kChars[i].id == c) return i;
    return 0;
  }
  int char_index(const char* path) const {
    for (size_t i = 0; i < kNumChars; ++i)
      if (char_path(i) == path) return int(i);
    return -1;
  }

  GVariant* char_props(size_t i) {
    GVariantBuilder b, fl;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_init(&fl, G_VARIANT_TYPE("as"));
    for (const char* f : kChars[i].flags) g_variant_builder_add(&fl, "s", f);
    g_variant_builder_add(&b, "{sv}", "UUID", g_variant_new_string(kChars[i].uuid));
    g_variant_builder_add(&b, "{sv}", "Service", g_variant_new_object_path(kServicePath));
    g_variant_builder_add(&b, "{sv}", "Flags", g_variant_builder_end(&fl));
    g_variant_builder_add(&b, "{sv}", "Notifying", g_variant_new_boolean(notifying[i]));
    return g_variant_builder_end(&b);
  }

  GVariant* managed_objects() {
    GVariantBuilder objs;
    g_variant_builder_init(&objs, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    {
      GVariantBuilder ifaces, props;
      g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
      g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&props, "{sv}", "UUID", g_variant_new_string(kFluffService));
      g_variant_builder_add(&props, "{sv}", "Primary", g_variant_new_boolean(TRUE));
      g_variant_builder_add(&ifaces, "{s@a{sv}}", "org.bluez.GattService1", g_variant_builder_end(&props));
      g_variant_builder_add(&objs, "{o@a{sa{sv}}}", kServicePath, g_variant_builder_end(&ifaces));
    }
    for (size_t i = 0; i < kNumChars; ++i) {
      GVariantBuilder ifaces;
      g_variant_builder_init(&ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
      g_variant_builder_add(&ifaces, "{s@a{sv}}", "org.bluez.GattCharacteristic1", char_props(i));
      g_variant_builder_add(&objs, "{o@a{sa{sv}}}", char_path(i).c_str(), g_variant_builder_end(&ifaces));
    }
    return g_variant_builder_end(&objs);
  }

  void push_event(Event e) {
    std::lock_guard<std::mutex> lk(mu);
    events.push_back(std::move(e));
  }

  static void on_method(GDBusConnection*, const gchar*, const gchar* path, const gchar* iface, const gchar* method,
                        GVariant* params, GDBusMethodInvocation* inv, gpointer user) {
    auto* self = static_cast<Impl*>(user);
    if (!g_strcmp0(iface, "org.freedesktop.DBus.ObjectManager") && !g_strcmp0(method, "GetManagedObjects")) {
      g_dbus_method_invocation_return_value(inv, g_variant_new("(@a{oa{sa{sv}}})", self->managed_objects()));
      return;
    }
    if (!g_strcmp0(iface, "org.bluez.LEAdvertisement1")) {  // Release
      g_dbus_method_invocation_return_value(inv, nullptr);
      return;
    }
    const int i = self->char_index(path);
    if (i < 0) {
      g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.NotSupported", "unknown object");
      return;
    }
    if (!g_strcmp0(method, "ReadValue")) {
      std::vector<uint8_t> v;
      if (self->on_read) {
        self->on_read(kChars[i].id, &v);  // e.g. a counter that only makes sense when read
      } else {
        std::lock_guard<std::mutex> lk(self->mu);
        v = self->value[i];  // the last notification
      }
      g_dbus_method_invocation_return_value(inv, g_variant_new("(@ay)", bytes_variant(v)));
    } else if (!g_strcmp0(method, "WriteValue")) {
      GVariant* arr = nullptr;
      GVariant* opts = nullptr;
      g_variant_get(params, "(@ay@a{sv})", &arr, &opts);
      gsize n = 0;
      const auto* p = static_cast<const uint8_t*>(g_variant_get_fixed_array(arr, &n, 1));
      self->push_event({Event::Write, kChars[i].id, std::vector<uint8_t>(p, p + n)});
      g_variant_unref(arr);
      g_variant_unref(opts);
      g_dbus_method_invocation_return_value(inv, nullptr);
    } else if (!g_strcmp0(method, "StartNotify") || !g_strcmp0(method, "StopNotify")) {
      const bool on = !g_strcmp0(method, "StartNotify");
      {
        std::lock_guard<std::mutex> lk(self->mu);
        self->notifying[i] = on;
      }
      self->push_event({on ? Event::Subscribed : Event::Unsubscribed, kChars[i].id, {}});
      g_dbus_method_invocation_return_value(inv, nullptr);
    } else {
      g_dbus_method_invocation_return_dbus_error(inv, "org.bluez.Error.NotSupported", method);
    }
  }

  static GVariant* on_get(GDBusConnection*, const gchar*, const gchar* path, const gchar* iface, const gchar* prop,
                          GError**, gpointer user) {
    auto* self = static_cast<Impl*>(user);
    if (!g_strcmp0(iface, "org.bluez.GattService1")) {
      if (!g_strcmp0(prop, "UUID")) return g_variant_new_string(kFluffService);
      if (!g_strcmp0(prop, "Primary")) return g_variant_new_boolean(TRUE);
    } else if (!g_strcmp0(iface, "org.bluez.LEAdvertisement1")) {
      if (!g_strcmp0(prop, "Type")) return g_variant_new_string("peripheral");
      if (!g_strcmp0(prop, "LocalName")) return g_variant_new_string(self->name.c_str());
      if (!g_strcmp0(prop, "ServiceUUIDs")) {
        const gchar* u[] = {kFluffService, nullptr};
        return g_variant_new_strv(u, 1);
      }
    } else {
      const int i = self->char_index(path);
      if (i >= 0) {
        GVariant* all = self->char_props(size_t(i));
        GVariant* v = g_variant_lookup_value(all, prop, nullptr);
        g_variant_unref(g_variant_ref_sink(all));
        return v;
      }
    }
    return nullptr;
  }

  void finish_registration(const char* what, GError* e) {
    std::lock_guard<std::mutex> lk(mu);
    if (e && error.empty()) error = std::string(what) + ": " + e->message;
    if (--pending == 0) {
      started = true;
      is_running = error.empty();
    }
    cv.notify_all();
  }

  static void on_registered(GObject* src, GAsyncResult* res, gpointer user) {
    auto* self = static_cast<Impl*>(user);
    GError* e = nullptr;
    GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
    if (r) g_variant_unref(r);
    self->finish_registration("BlueZ registration", e);
    if (e) g_error_free(e);
  }

  static gboolean flush_out(gpointer user) {  // runs on the BLE thread
    auto* self = static_cast<Impl*>(user);
    std::deque<std::pair<size_t, std::vector<uint8_t>>> q;
    {
      std::lock_guard<std::mutex> lk(self->mu);
      q.swap(self->out);
    }
    for (auto& [i, v] : q) {
      GVariantBuilder ch;
      g_variant_builder_init(&ch, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&ch, "{sv}", "Value", bytes_variant(v));
      g_dbus_connection_emit_signal(self->bus, nullptr, char_path(i).c_str(), "org.freedesktop.DBus.Properties",
                                    "PropertiesChanged",
                                    g_variant_new("(sa{sv}as)", "org.bluez.GattCharacteristic1", &ch, nullptr), nullptr);
    }
    return G_SOURCE_REMOVE;
  }

  void run() {
    g_main_context_push_thread_default(ctx);
    GError* e = nullptr;
    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &e);
    auto fail = [&](const std::string& msg) {
      std::lock_guard<std::mutex> lk(mu);
      error = msg;
      started = true;
      cv.notify_all();
    };
    if (!bus) {
      fail(std::string("cannot open the system D-Bus: ") + (e ? e->message : "?"));
      if (e) g_error_free(e);
      g_main_context_pop_thread_default(ctx);
      return;
    }
    const std::string adapter_path = "/org/bluez/" + adapter;
    GVariant* addr = g_dbus_connection_call_sync(bus, "org.bluez", adapter_path.c_str(), "org.freedesktop.DBus.Properties",
                                                 "Get", g_variant_new("(ss)", "org.bluez.Adapter1", "Address"), nullptr,
                                                 G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &e);
    if (!addr) {
      fail("no Bluetooth adapter " + adapter + " (" + (e ? e->message : "?") + ")");
      if (e) g_error_free(e);
      g_main_context_pop_thread_default(ctx);
      return;
    }
    GVariant* inner = nullptr;
    g_variant_get(addr, "(v)", &inner);
    address = g_variant_get_string(inner, nullptr);
    g_variant_unref(inner);
    g_variant_unref(addr);
    // Make sure the adapter is powered (it is on most systems; a no-op then).
    GVariant* pw = g_dbus_connection_call_sync(bus, "org.bluez", adapter_path.c_str(), "org.freedesktop.DBus.Properties",
                                               "Set",
                                               g_variant_new("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean(TRUE)),
                                               nullptr, G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
    if (pw) g_variant_unref(pw);

    node = g_dbus_node_info_new_for_xml(kXml, nullptr);
    static const GDBusInterfaceVTable vt = {&Impl::on_method, &Impl::on_get, nullptr, {nullptr}};
    auto reg = [&](const char* path, const char* iface) {
      GDBusInterfaceInfo* ii = g_dbus_node_info_lookup_interface(node, iface);
      const guint id = g_dbus_connection_register_object(bus, path, ii, &vt, this, nullptr, &e);
      if (id) reg_ids.push_back(id);
      return id != 0;
    };
    bool ok = reg(kAppPath, "org.freedesktop.DBus.ObjectManager") && reg(kServicePath, "org.bluez.GattService1") &&
              reg(kAdvPath, "org.bluez.LEAdvertisement1");
    for (size_t i = 0; ok && i < kNumChars; ++i) ok = reg(char_path(i).c_str(), "org.bluez.GattCharacteristic1");
    if (!ok) {
      fail(std::string("cannot export D-Bus objects: ") + (e ? e->message : "?"));
      if (e) g_error_free(e);
      g_main_context_pop_thread_default(ctx);
      return;
    }
    {
      std::lock_guard<std::mutex> lk(mu);
      pending = 2;
    }
    GVariantBuilder none;
    g_variant_builder_init(&none, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(bus, "org.bluez", adapter_path.c_str(), "org.bluez.GattManager1", "RegisterApplication",
                           g_variant_new("(oa{sv})", kAppPath, &none), nullptr, G_DBUS_CALL_FLAGS_NONE, 10000, nullptr,
                           &Impl::on_registered, this);
    g_variant_builder_init(&none, G_VARIANT_TYPE("a{sv}"));
    g_dbus_connection_call(bus, "org.bluez", adapter_path.c_str(), "org.bluez.LEAdvertisingManager1",
                           "RegisterAdvertisement", g_variant_new("(oa{sv})", kAdvPath, &none), nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &Impl::on_registered, this);
    g_main_loop_run(loop);
    // Shutting down: unregister (best effort), unexport.
    GVariant* r = g_dbus_connection_call_sync(bus, "org.bluez", adapter_path.c_str(), "org.bluez.LEAdvertisingManager1",
                                              "UnregisterAdvertisement", g_variant_new("(o)", kAdvPath), nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) g_variant_unref(r);
    r = g_dbus_connection_call_sync(bus, "org.bluez", adapter_path.c_str(), "org.bluez.GattManager1", "UnregisterApplication",
                                    g_variant_new("(o)", kAppPath), nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
    if (r) g_variant_unref(r);
    for (guint id : reg_ids) g_dbus_connection_unregister_object(bus, id);
    reg_ids.clear();
    g_dbus_connection_flush_sync(bus, nullptr, nullptr);
    g_object_unref(bus);
    bus = nullptr;
    g_dbus_node_info_unref(node);
    node = nullptr;
    g_main_context_pop_thread_default(ctx);
  }
};
GattServer::GattServer() : impl_(new Impl) {}
GattServer::~GattServer() { stop(); }
bool GattServer::available() { return true; }
const char* GattServer::backend() { return "BlueZ"; }

bool GattServer::start(const std::string& adapter, const std::string& name, std::string* err) {
  stop();
  impl_.reset(new Impl);
  Impl& s = *impl_;
  s.on_read = on_read;
  s.adapter = adapter.empty() ? kDefaultAdapter : adapter;
  s.name = name.empty() ? "Furby" : name;
  s.ctx = g_main_context_new();
  s.loop = g_main_loop_new(s.ctx, FALSE);
  s.thread = std::thread([&s] { s.run(); });
  std::unique_lock<std::mutex> lk(s.mu);
  s.cv.wait_for(lk, std::chrono::seconds(15), [&] { return s.started; });
  if (!s.started || !s.error.empty()) {
    *err = s.started ? s.error : "BlueZ did not answer the registration";
    lk.unlock();
    stop();
    return false;
  }
  return true;
}

void GattServer::stop() {
  if (!impl_ || !impl_->loop) return;
  Impl& s = *impl_;
  g_main_context_invoke(s.ctx, [](gpointer l) -> gboolean {
    g_main_loop_quit(static_cast<GMainLoop*>(l));
    return G_SOURCE_REMOVE;
  }, s.loop);
  if (s.thread.joinable()) s.thread.join();
  g_main_loop_unref(s.loop);
  g_main_context_unref(s.ctx);
  s.loop = nullptr;
  s.ctx = nullptr;
  std::lock_guard<std::mutex> lk(s.mu);
  s.is_running = false;
}

bool GattServer::running() const {
  if (!impl_) return false;
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->is_running;
}

std::string GattServer::status() const {
  if (!impl_) return "stopped";
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->is_running) return impl_->error.empty() ? "stopped" : "failed: " + impl_->error;
  int subs = 0;
  for (bool n : impl_->notifying) subs += n;
  return "advertising as \"" + impl_->name + "\" on " + impl_->adapter + " (" + impl_->address + "), " +
         std::to_string(subs) + (subs == 1 ? " subscription" : " subscriptions");
}

std::vector<GattServer::Event> GattServer::drain() {
  std::vector<Event> v;
  if (!impl_) return v;
  std::lock_guard<std::mutex> lk(impl_->mu);
  v.assign(impl_->events.begin(), impl_->events.end());
  impl_->events.clear();
  return v;
}

void GattServer::notify(Char ch, const std::vector<uint8_t>& value) {
  if (!impl_ || !impl_->ctx) return;
  Impl& s = *impl_;
  const size_t i = s.index(ch);
  {
    std::lock_guard<std::mutex> lk(s.mu);
    s.value[i] = value;
    if (!s.is_running || !s.notifying[i]) return;
    s.out.emplace_back(i, value);
  }
  g_main_context_invoke(s.ctx, &Impl::flush_out, &s);
}

#elif defined(FURBULATOR_HAVE_WINRT)

// Windows 10 1703+: the Windows Runtime's GATT server (GattServiceProvider), which makes the system's
// Bluetooth stack advertise the Fluff service. The stack owns Generic Access, so the advertised name
// is whatever the computer is called in Bluetooth settings; the service UUID is what clients find.
namespace {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace Streams = winrt::Windows::Storage::Streams;

template <typename T>
std::wstring widen(const T& s) {
  if (s.empty()) return L"";
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
  std::wstring w(size_t(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
  return w;
}
std::string narrow(const winrt::hstring& s) {
  if (s.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
  std::string v(size_t(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), v.data(), n, nullptr, nullptr);
  return v;
}
std::string hr_text(winrt::hresult hr) {  // "0x80070005 (the text Windows gives for it)"
  char hex[16];
  std::snprintf(hex, sizeof hex, "0x%08X", uint32_t(hr.value));
  std::string code = hex;
  if (const std::string t = narrow(winrt::to_hstring(hr)); !t.empty()) code += " (" + t + ")";
  return code;
}
winrt::guid to_guid(const char* s) {
  winrt::guid g = {};
  char tmp[37] = {};
  std::snprintf(tmp, sizeof tmp, "%s", s);
  const auto hex = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
  const long long a = std::strtoll(std::string(tmp, 8).c_str(), nullptr, 16);
  const int b = int(std::strtol(std::string(tmp + 9, 4).c_str(), nullptr, 16));
  const int c = int(std::strtol(std::string(tmp + 14, 4).c_str(), nullptr, 16));
  g.Data1 = uint32_t(a);
  g.Data2 = uint16_t(b);
  g.Data3 = uint16_t(c);
  for (int i = 0; i < 8; ++i) g.Data4[i] = uint8_t(hex(tmp[19 + 2 * i]) << 4 | hex(tmp[20 + 2 * i]));
  return g;
}

struct WinCharDef {
  GattServer::Char id;
  const char* uuid;
  bool notify;  // a Listen characteristic: it holds the last notified value
};
const WinCharDef kChars[] = {
    {GattServer::Char::GeneralPlusListen, "dab91382-b5a1-e29c-b041-bcd562613bde", true},
    {GattServer::Char::GeneralPlusWrite, "dab91383-b5a1-e29c-b041-bcd562613bde", false},
    {GattServer::Char::NordicListen, "dab90756-b5a1-e29c-b041-bcd562613bde", true},
    {GattServer::Char::NordicWrite, "dab90757-b5a1-e29c-b041-bcd562613bde", false},
    {GattServer::Char::F2FListen, "dab91440-b5a1-e29c-b041-bcd562613bde", true},
    {GattServer::Char::F2FWrite, "dab91441-b5a1-e29c-b041-bcd562613bde", false},
    {GattServer::Char::RSSIListen, "dab90755-b5a1-e29c-b041-bcd562613bde", true},
    {GattServer::Char::FileWrite, "dab90758-b5a1-e29c-b041-bcd562613bde", false},
};
constexpr size_t kNumChars = sizeof(kChars) / sizeof(kChars[0]);
constexpr const char* kFluffService = "dab91435-b5a1-e29c-b041-bcd562613bde";

std::vector<uint8_t> from_buffer(const Streams::IBuffer& buffer) {
  std::vector<uint8_t> v(buffer ? buffer.Length() : 0);
  if (!v.empty()) Streams::DataReader::FromBuffer(buffer).ReadBytes(winrt::array_view<uint8_t>(v));
  return v;
}
Streams::IBuffer to_buffer(const std::vector<uint8_t>& v) {
  Streams::DataWriter w;
  if (!v.empty()) w.WriteBytes(winrt::array_view<const uint8_t>(v));
  Streams::IBuffer b = w.DetachBuffer();
  w.Close();
  return b;
}
std::string advertising_hint();  // defined below, with the rest of the server

}  // namespace

struct GattServer::Impl {
  std::string name, error;  // the computer's Bluetooth name; why start() failed
  std::function<void(GattServer::Char, std::vector<uint8_t>*)> on_read;  // GattServer::on_read, copied at start
  bool stop_flag = false;
  mutable std::mutex mu;    // guards what follows
  bool is_running = false;
  bool notifying[kNumChars] = {};
  std::vector<uint8_t> value[kNumChars];
  std::deque<Event> events;

  // The Windows Runtime objects live in the GATT thread's apartment, which does not outlive stop():
  // they are made, used and dropped there. It polls a stop flag every 50 ms.
  GattServiceProvider provider{nullptr};
  GattLocalCharacteristic chars[kNumChars]{};
  winrt::com_ptr<IUnknown> console;  // a GUI program's messages get nowhere without a terminal

  ~Impl() {
    if (console) {
      // Give stdout back to Windows before the object goes; its private handle would leak.
      std::fflush(stdout);
      std::freopen("CONOUT$", "w", stdout);
    }
  }

  int index_of(GattLocalCharacteristic const& ch) const {  // on the GATT thread
    if (!ch) return -1;
    for (size_t i = 0; i < kNumChars; ++i)
      if (chars[i] && chars[i] == ch) return int(i);
    return -1;
  }

  void push_event(Event e) {
    std::lock_guard<std::mutex> lk(mu);
    events.push_back(std::move(e));
  }

  void fail(const std::string& msg) {
    std::lock_guard<std::mutex> lk(mu);
    if (error.empty()) error = msg;
  }

  void on_write(GattLocalCharacteristic const& ch, GattWriteRequestedEventArgs const& args) {
    // Acknowledge a write-with-response at once: the callbacks can run on threads of their own, in any
    // order, and this flip book survives that (the link's periodic state packets drive the recoveries).
    // A write without response must not be answered.
    const GattWriteRequest request = args.GetRequestAsync().get();
    if (!request) return;
    const std::vector<uint8_t> data = from_buffer(request.Value());
    if (request.Option() == GattWriteOption::WriteWithResponse) request.Respond();
    const int i = index_of(ch);
    if (i >= 0) push_event({Event::Write, kChars[i].id, data});
  }

  void on_read(GattLocalCharacteristic const& ch, GattReadRequestedEventArgs const& args) {
    const GattReadRequest request = args.GetRequestAsync().get();
    if (!request) return;
    const int i = index_of(ch);
    std::vector<uint8_t> v;
    if (on_read) {
      on_read(i >= 0 ? kChars[i].id : GattServer::Char::GeneralPlusListen, &v);
    } else if (i >= 0) {
      std::lock_guard<std::mutex> lk(mu);
      v = value[size_t(i)];
    }
    request.RespondWithValue(to_buffer(v));
  }

  void on_subscribed(GattLocalCharacteristic const& ch, IInspectable const&) {
    const int i = index_of(ch);
    if (i < 0) return;
    bool now = false, any = false;
    {
      std::lock_guard<std::mutex> lk(mu);
      now = notifying[size_t(i)] = ch.SubscribedClients().Size() != 0;
      for (bool n : notifying) any = any || n;
      is_running = any;  // running() answers "an app is connected", as on Linux
    }
    push_event({now ? Event::Subscribed : Event::Unsubscribed, kChars[i].id, {}});
  }

  bool stopping() {
    std::lock_guard<std::mutex> lk(mu);
    return stop_flag;
  }

  void run();

};
void GattServer::Impl::run() {
  try {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
  } catch (const winrt::hresult_error& e) {
    return fail("cannot start the Windows Runtime in the Bluetooth thread: " + hr_text(e.code()));
  }
  try {
    BluetoothAdapter adapter = BluetoothAdapter::GetDefaultAsync().get();
    if (!adapter) {  // Windows can switch it on for the app (a desktop app may ask)
      std::printf("Bluetooth is off: asking Windows to turn it on\n");
      winrt::Windows::Devices::Radios::Radio radio{nullptr};  // the Bluetooth one
      for (const auto& r : winrt::Windows::Devices::Radios::Radio::GetRadiosAsync().get())
        if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth) radio = r;
      if (!radio) return fail("no Bluetooth adapter: turn Bluetooth on (Settings > Bluetooth & devices)");
      const auto access = radio.RequestAccessAsync().get();
      if (access != winrt::Windows::Devices::Radios::RadioAccessStatus::Allowed)
        return fail("this program may not use the Bluetooth radio (Settings > Privacy & security > Radios)");
      radio.SetStateAsync(winrt::Windows::Devices::Radios::RadioState::On).get();
      for (int k = 0; k < 100 && !adapter; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        adapter = BluetoothAdapter::GetDefaultAsync().get();
      }
      if (!adapter) return fail("Bluetooth could not be turned on");
    }
    if (!adapter.IsLowEnergySupported()) return fail("the Bluetooth adapter has no Bluetooth LE");
    if (!adapter.IsPeripheralRoleSupported())
      return fail("the Bluetooth adapter cannot act as a Bluetooth LE peripheral (the GATT server needs one that can)");
    name = narrow(adapter.Name());

    const GattServiceProviderResult res = GattServiceProvider::CreateAsync(to_guid(kFluffService)).get();
    if (res.Error() != BluetoothError::Success)
      return fail("cannot create the GATT service: " + narrow(winrt::to_hstring(res.Error())));
    provider = res.ServiceProvider();
    for (size_t i = 0; i < kNumChars; ++i) {
      GattLocalCharacteristicParameters p;
      auto props = GattCharacteristicProperties::Read | GattCharacteristicProperties::Write;
      props = kChars[i].notify ? props | GattCharacteristicProperties::Notify : props | GattCharacteristicProperties::WriteWithoutResponse;
      p.CharacteristicProperties(props);
      p.UserDescription(winrt::to_hstring(kChars[i].uuid));  // the name an app that shows one will show
      const GattLocalCharacteristicResult cr = provider.Service().CreateCharacteristicAsync(to_guid(kChars[i].uuid), p).get();
      if (cr.Error() != BluetoothError::Success)
        return fail(std::string("cannot create the ") + char_name(kChars[i].id) + " characteristic (" +
                    narrow(winrt::to_hstring(cr.Error())) + ")");
      const GattLocalCharacteristic c = cr.Characteristic();
      chars[i] = c;
      c.WriteRequested([this](GattLocalCharacteristic const& sender, GattWriteRequestedEventArgs const& args) {
        on_write(sender, args);
      });
      if (kChars[i].notify) {
        c.ReadRequested([this](GattLocalCharacteristic const& sender, GattReadRequestedEventArgs const& args) {
          on_read(sender, args);
        });
        c.SubscribedClientsChanged([this](GattLocalCharacteristic const& sender, IInspectable const&) { on_subscribed(sender, {}); });
      }
    }
    // Discoverable and connectable (GattServiceProviderAdvertisingParameters' defaults): the
    // advertisement carries the Fluff service UUID, which is how the apps find the toy.
    provider.StartAdvertising();
    const auto live = [](GattServiceProviderAdvertisementStatus st) {
      return st == GattServiceProviderAdvertisementStatus::Started ||
             st == GattServiceProviderAdvertisementStatus::StartedWithoutAllAdvertisementData;
    };
    bool up = false;
    for (int i = 0; !up && i < 200; ++i) {  // the request goes to the radio asynchronously
      const auto st = provider.AdvertisementStatus();
      if (live(st)) up = true;
      else if (st == GattServiceProviderAdvertisementStatus::Aborted) return fail(advertising_hint());
      else std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!up) return fail(advertising_hint());
    {
      std::lock_guard<std::mutex> lk(mu);
      is_running = true;  // it listens for apps; connections then show in status()
    }
    // Up, then wait for stop(): a status that turns to Aborted on its own would mean the advertisement
    // went away, but the API reports that through events, which are not worth a thread of their own.
    while (!stopping()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  } catch (const winrt::hresult_error& e) {
    fail("Windows Runtime: " + narrow(e.message()) + " (" + hr_text(e.code()) + ")");
  } catch (const std::exception& e) {
    fail(e.what());
  }
  for (auto& c : chars) c = nullptr;
  provider = nullptr;
  std::lock_guard<std::mutex> lk(mu);
  is_running = false;
  for (bool& n : notifying) n = false;
}

std::string advertising_hint() {
  return "the Bluetooth stack refused to advertise (turn Bluetooth on; the radio may be off, or another "
         "program may already be advertising)";
}

}  // namespace
GattServer::GattServer() : impl_(new Impl) {}
GattServer::~GattServer() = default;
bool GattServer::available() { return true; }
const char* GattServer::backend() { return "Windows"; }

bool GattServer::start(const std::string& adapter, const std::string& name, std::string* err) {
  stop();
  // Windows always uses its default adapter: the name is then the computer's (Generic Access is the stack's).
  impl_->on_read = on_read;
  err->clear();
  if (!thread) thread = CreateThread(nullptr, 0, &GattServer::entry, this, 0, nullptr);
  if (!thread) {
    *err = "cannot start the Bluetooth thread";
    return false;
  }
  bool up = false;
  for (int i = 0; i < 300; ++i) {  // the adapter query and the registration take a moment: 15 s at most
    {
      std::lock_guard<std::mutex> lk(impl_->mu);
      if (impl_->is_running || !impl_->error.empty()) {
        up = impl_->is_running;
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (!up) {
    {
      std::lock_guard<std::mutex> lk(impl_->mu);
      *err = impl_->error.empty() ? "the Bluetooth server did not come up" : impl_->error;
    }
    stop();
    return false;
  }
  return true;
}

DWORD WINAPI GattServer::entry(LPVOID arg) {
  static_cast<GattServer*>(arg)->impl_->run();
  return 0;
}

void GattServer::stop() {
  if (!impl_ || !thread) return;
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->stop_flag = true;
  }
  ::WaitForSingleObject(thread, INFINITE);  // run() polls the flag every 50 ms
  ::CloseHandle(thread);
  thread = nullptr;
  std::lock_guard<std::mutex> lk(impl_->mu);
  impl_->is_running = false;
}

bool GattServer::running() const {
  if (!impl_) return false;
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->is_running;
}

std::string GattServer::status() const {
  if (!impl_) return "stopped";
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!impl_->error.empty()) return "failed: " + impl_->error;
  int subs = 0;
  for (bool n : impl_->notifying) subs += n;
  const std::string who = impl_->name.empty() ? std::string("this computer") : "this computer (\"" + impl_->name + "\")";
  if (!impl_->is_running) return "advertising the Fluff service on " + who;
  if (subs == 0) return "advertising the Fluff service on " + who + ": no app connected";
  return "advertising the Fluff service on " + who + ", " + std::to_string(subs) + (subs == 1 ? " subscription" : " subscriptions");
}

std::vector<GattServer::Event> GattServer::drain() {
  std::vector<Event> v;
  if (!impl_) return v;
  std::lock_guard<std::mutex> lk(impl_->mu);
  v.assign(impl_->events.begin(), impl_->events.end());
  impl_->events.clear();
  return v;
}

void GattServer::notify(Char ch, const std::vector<uint8_t>& value) {
  if (!impl_) return;
  size_t i = kNumChars;
  for (size_t k = 0; k < kNumChars; ++k)
    if (kChars[k].id == ch) i = k;
  if (i == kNumChars || !kChars[i].notify) return;
  GattLocalCharacteristic c{nullptr};
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->value[i] = value;  // also what a later read gets
    if (!impl_->notifying[i]) return;
    c = impl_->chars[i];
  }
  if (!c) return;
  c.NotifyValueAsync(to_buffer(value));  // delivered from this thread's apartment, in this order
#elif defined(FURBULATOR_HAVE_IOS_BLUETOOTH)

// macOS 11+: CoreBluetooth's CBPeripheralManager, which makes the Mac's Bluetooth controller advertise
// the Fluff service and serve its characteristics.
//
// CoreBluetooth only has an Objective-C interface, so the objects it gives are driven through the
// runtime's message sends, and the delegate it calls is a class made at start() (hence this file's
// .mm extension; everything but the @autoreleasepool is plain C++).
namespace {

template <typename... A>
id send(id o, const char* s, A... a) {
  return reinterpret_cast<id (*)(id, SEL, A...)>(objc_msgSend)(o, sel_registerName(s), a...);
}
template <typename... A>
BOOL send_bool(id o, const char* s, A... a) {
  return reinterpret_cast<BOOL (*)(id, SEL, A...)>(objc_msgSend)(o, sel_registerName(s), a...);
}
template <typename T>
T number_of(id o, const char* s) {  // -length, -offset ...: an NSUInteger
  return reinterpret_cast<T (*)(id, SEL)>(objc_msgSend)(o, sel_registerName(s));
}
id ns_string(const char* s) {
  return send(reinterpret_cast<id>(objc_getClass("NSString")), "stringWithUTF8String:", s);
}
std::string utf8(id s) {
  if (!s) return {};
  const char* p = reinterpret_cast<const char* (*)(id, SEL)>(objc_msgSend)(s, sel_registerName("UTF8String"));
  return p ? p : "";
}
id cb_uuid(const char* s) {  // +[CBUUID UUIDWithString:]
  const std::string str(s);
  return send(reinterpret_cast<id>(objc_getClass("CBUUID")), "UUIDWithString:", ns_string(str.c_str()));
}
id data_of(const std::vector<uint8_t>& v) {  // -[NSData initWithBytes:length:]
  return send(send(reinterpret_cast<id>(objc_getClass("NSData")), "alloc"), "initWithBytes:length:",
              v.empty() ? nullptr : static_cast<const void*>(v.data()), v.size());
}
std::vector<uint8_t> bytes_of(id data) {
  std::vector<uint8_t> v;
  if (!data) return v;
  const NSUInteger n = number_of<NSUInteger>(data, "length");
  const auto* p = reinterpret_cast<const uint8_t* (*)(id, SEL)>(objc_msgSend)(data, sel_registerName("bytes"));
  if (p && n) v.assign(p, p + n);
  return v;
}
std::vector<id> items_of(id array) {  // -count / -objectAtIndex: (an NSArray)
  std::vector<id> v;
  if (!array) return v;
  const NSUInteger n = number_of<NSUInteger>(array, "count");
  for (NSUInteger i = 0; i < n; ++i) v.push_back(send(array, "objectAtIndex:", i));
  return v;
}

constexpr const char* kFluffService = "dab91435-b5a1-e29c-b041-bcd562613bde";
struct MacCharDef {
  GattServer::Char id;
  const char* uuid;
  NSUInteger props;  // CBCharacteristicProperties
};
constexpr NSUInteger kPropsListen = CBCharacteristicPropertyRead | CBCharacteristicPropertyNotify;
constexpr NSUInteger kPropsWrite =
    CBCharacteristicPropertyRead | CBCharacteristicPropertyWrite | CBCharacteristicPropertyWriteWithoutResponse;
const MacCharDef kChars[] = {
    {GattServer::Char::GeneralPlusListen, "dab91382-b5a1-e29c-b041-bcd562613bde", kPropsListen},
    {GattServer::Char::GeneralPlusWrite, "dab91383-b5a1-e29c-b041-bcd562613bde", kPropsWrite},
    {GattServer::Char::NordicListen, "dab90756-b5a1-e29c-b041-bcd562613bde", kPropsListen},
    {GattServer::Char::NordicWrite, "dab90757-b5a1-e29c-b041-bcd562613bde", kPropsWrite},
    {GattServer::Char::F2FListen, "dab91440-b5a1-e29c-b041-bcd562613bde", kPropsListen},
    {GattServer::Char::F2FWrite, "dab91441-b5a1-e29c-b041-bcd562613bde", kPropsWrite},
    {GattServer::Char::RSSIListen, "dab90755-b5a1-e29c-b041-bcd562613bde", kPropsListen},
    {GattServer::Char::FileWrite, "dab90758-b5a1-e29c-b041-bcd562613bde", kPropsWrite},
};
constexpr size_t kNumChars = sizeof(kChars) / sizeof(kChars[0]);

// The server itself; CoreBluetooth's objects are touched only on its queue (one event at a time).
struct MacServer {
  std::string name, address;  // the name the Mac advertises; the controller's address, if it says
  std::string error;          // why start() failed
  bool is_running = false;    // advertising, then true while an app is subscribed

  mutable std::mutex mu;  // the rest of the members below
  bool notifying[kNumChars] = {};
  std::vector<uint8_t> value[kNumChars];
  std::deque<GattServer::Event> events;
  bool stop_flag = false;

  dispatch_queue_t queue = nullptr;
  id manager = nil, service = nil;
  id chars[kNumChars] = {};
  std::thread thread;

  void push_event(GattServer::Event e) {
    std::lock_guard<std::mutex> lk(mu);
    events.push_back(std::move(e));
  }
  void fail(const std::string& msg) {
    std::lock_guard<std::mutex> lk(mu);
    if (error.empty()) error = msg;
    is_running = false;
  }
  int index_of(id c) const {  // on the queue
    for (size_t i = 0; i < kNumChars; ++i)
      if (chars[i] && chars[i] == c) return int(i);
    return -1;
  }

  void updated_state();
  void add_service();
  void added_service(id err);
  void write_requests(id requests);
  void read(id request);
  void subscribed(id characteristic, bool on);
  void teardown();
};

int manager_state(id manager) {
  return reinterpret_cast<int (*)(id, SEL)>(objc_msgSend)(manager, sel_registerName("state"));
}

void MacServer::updated_state() {
  switch (manager_state(manager)) {  // CBManagerState
    case CBManagerStatePoweredOn: return add_service();
    case CBManagerStatePoweredOff:
      return fail("Bluetooth is off (turn it on in the menu bar or in System Settings > Bluetooth)");
    case CBManagerStateUnauthorized:
      return fail("this program may not use Bluetooth (allow it in System Settings > Privacy & Security > Bluetooth)");
    case CBManagerStateUnsupported: return fail("Bluetooth is not available on this Mac");
    default: return fail("Bluetooth is not ready yet: try again in a moment");
  }
}

void MacServer::add_service() {
  id manager_ = manager;
  NSMutableArray* list = [[NSMutableArray alloc] init];
  for (size_t i = 0; i < kNumChars; ++i) {
    NSData* none = nil;
    NSString* uuid = [NSString stringWithUTF8String:kChars[i].uuid];
    CBMutableCharacteristic* ch = [[CBMutableCharacteristic alloc] initWithType:[CBUUID UUIDWithString:uuid]
                                                                     properties:kChars[i].props
                                                                          value:none
                                                                    permissions:CBAttributePermissionsReadable |
                                                                                CBAttributePermissionsWriteable];
    chars[i] = ch;
    [list addObject:ch];
  }
  NSString* fluff = [NSString stringWithUTF8String:kFluffService];
  CBMutableService* serv = [[CBMutableService alloc] initWithType:[CBUUID UUIDWithString:fluff] primary:YES];
  [serv setCharacteristics:list];
  // The user description descriptor ("GeneralPlusListen" ...): what apps that show characteristic names show.
  // The descriptors cannot be added once the service is, so they go in here.
  for (size_t i = 0; i < kNumChars; ++i) {
    CBMutableDescriptor* desc = [[CBMutableDescriptor alloc]
        initWithType:[CBUUID UUIDWithString:CBUUIDCharacteristicUserDescriptionString]
                 value:[NSString stringWithUTF8String:char_name(kChars[i].id)]];
    [(CBMutableCharacteristic*)chars[i] setDescriptors:@[desc]];
  }
  service = serv;
  [manager_ addService:serv];
}

void MacServer::added_service(id err) {
  if (err) return fail("cannot add the Fluff service: " + utf8(send(err, "localizedDescription")));
  // Built in Objective-C, like the CoreBluetooth samples: the compiler then takes care of the objects'
  // lifetimes, which message forwarding would leave to chance.
  id pm = manager;
  NSMutableDictionary* adv = [[NSMutableDictionary alloc] init];
  NSArray* uuids = @[[CBUUID UUIDWithString:@"dab91435-b5a1-e29c-b041-bcd562613bde"]];
  [adv setObject:uuids forKey:CBAdvertisementDataServiceUUIDsKey];
  [pm startAdvertising:adv];
  // -startAdvertising: returns at once; -isAdvertising turns YES a moment later (once the main queue ran
  // again), which start() waits for.
  std::lock_guard<std::mutex> lk(mu);
  is_running = true;
}

void MacServer::write_requests(id requests) {  // CBATTRequest objects, answered with one reply
  id first = nil;
  for (id request : items_of(requests)) {
    const int i = index_of(send(request, "characteristic"));
    if (i < 0) continue;
    first = first ? first : request;
    std::vector<uint8_t> v = bytes_of(send(request, "value"));
    const NSUInteger off = number_of<NSUInteger>(request, "offset");  // long writes come in pieces
    if (off > 0 && off < v.size()) v.assign(v.begin() + ptrdiff_t(off), v.end());
    push_event({GattServer::Event::Write, kChars[i].id, v});
  }
  if (first) send(manager, "respondToRequest:withResult:", first, CBATTErrorSuccess);
}

void MacServer::read(id request) {
  const int i = index_of(send(request, "characteristic"));
  std::vector<uint8_t> v;
  if (i >= 0) {
    std::lock_guard<std::mutex> lk(mu);
    v = value[size_t(i)];  // the last notification, as on Linux and Windows
  }
  send(request, "setValue:", data_of(v));
  send(manager, "respondToRequest:withResult:", request, CBATTErrorSuccess);
}

void MacServer::subscribed(id characteristic, bool on) {
  const int i = index_of(characteristic);
  if (i < 0) return;
  bool any = false;
  {
    std::lock_guard<std::mutex> lk(mu);
    notifying[size_t(i)] = on;
    for (bool n : notifying) any = any || n;
    is_running = any;  // "an app is connected", as on Linux
  }
  push_event({on ? GattServer::Event::Subscribed : GattServer::Event::Unsubscribed, kChars[i].id, {}});
}

void MacServer::teardown() {
  // Stopped from the server's thread, which is not CoreBluetooth's, so that no event of the manager runs
  // while the objects below are let go. (The queue's block captures nothing: objects may already be gone.)
  if (manager) {
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(manager, sel_registerName("stopAdvertising"));
    send(manager, "setDelegate:", (id)nil);
  }
  dispatch_sync(queue, ^{
  });
  manager = (id)nil;
  service = (id)nil;
  for (auto& c : chars) c = (id)nil;
  std::lock_guard<std::mutex> lk(mu);
  is_running = false;
  for (bool& n : notifying) n = false;
}

MacServer* g_server = nullptr;  // whose delegate CoreBluetooth is calling (one server per program)

// Every delegate method lands here; delegate_class() gives each selector this implementation.
void delegate_dispatch(__unsafe_unretained id self, SEL cmd, id a, id b, id c) {
  (void)self;
  (void)b;
  MacServer* sv = g_server;
  if (!sv) return;
  const std::string s = sel_getName(cmd);
  if (s == "peripheralManagerDidUpdateState:") return sv->updated_state();
  if (s == "peripheralManager:didAddService:error:") return sv->added_service(c);
  if (s == "peripheralManager:didReceiveReadRequest:") return sv->read(a);
  if (s == "peripheralManager:didReceiveWriteRequests:") return sv->write_requests(a);
  if (s == "peripheralManager:central:didSubscribeToCharacteristic:") return sv->subscribed(c, true);
  if (s == "peripheralManager:central:didUnsubscribeFromCharacteristic:") return sv->subscribed(c, false);
}

Class delegate_class() {  // made once: an NSObject subclass with those six methods
  static Class cls = [] {
    Class c = objc_allocateClassPair(objc_getClass("NSObject"), "FurbulatorBleDelegate", 0);
    for (const char* name : {"peripheralManagerDidUpdateState:", "peripheralManager:didAddService:error:",
                              "peripheralManager:didReceiveWriteRequests:", "peripheralManager:didReceiveReadRequest:",
                              "peripheralManager:central:didSubscribeToCharacteristic:",
                              "peripheralManager:central:didUnsubscribeFromCharacteristic:"})
      class_addMethod(c, sel_registerName(name), reinterpret_cast<IMP>(&delegate_dispatch), "v@:@@@");
    objc_registerClassPair(c);
    return c;
  }();
  return cls;
}

std::string controller_address() {  // +[IOBluetoothHostController defaultController] -addressAsString
  Class hc = objc_getClass("IOBluetoothHostController");
  if (!hc) return {};
  id controller =
      reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(reinterpret_cast<id>(hc), sel_registerName("defaultController"));
  return controller ? utf8(send(controller, "addressAsString")) : std::string();
}

bool bundle_has_bluetooth_usage() {  // a bundle without this key is refused, silently
  id bundle = send(reinterpret_cast<id>(objc_getClass("NSBundle")), "mainBundle");
  if (!bundle) return true;
  id info = send(bundle, "infoDictionary");
  return info && send(info, "objectForKey:", ns_string("NSBluetoothAlwaysUsageDescription"));
}

}  // namespace

struct GattServer::Impl {
  MacServer server;
  id manager = nil, delegate = nil;

  // The server's thread is joined by stop(), or here if the object goes while it still runs (a joinable
  // std::thread cannot be destroyed).
  ~Impl() {
    {
      std::lock_guard<std::mutex> lk(server.mu);
      server.stop_flag = true;
    }
    if (server.thread.joinable()) server.thread.join();
  }

  void run() {  // the server's thread: makes the peripheral manager, then waits for stop()
    @autoreleasepool {  // ARC looks after the objects made below
      id options = send(reinterpret_cast<id>(objc_getClass("NSDictionary")), "dictionaryWithObject:forKey:",
                        send(reinterpret_cast<id>(objc_getClass("NSNumber")), "numberWithBool:", NO),
                        ns_string("CBPeripheralManagerOptionShowPowerAlertKey"));
      dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);  // CoreBluetooth's events come here
      manager = send(send(reinterpret_cast<id>(objc_getClass("CBPeripheralManager")), "alloc"),
                     "initWithDelegate:queue:options:", delegate, queue, options);
      {
        std::lock_guard<std::mutex> lk(server.mu);
        server.queue = queue;
        server.manager = manager;
        g_server = &server;
      }
      for (;;) {
        {
          std::lock_guard<std::mutex> lk(server.mu);
          if (server.stop_flag) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      server.teardown();
      {
        std::lock_guard<std::mutex> lk(server.mu);
        g_server = nullptr;
      }
      manager = nil;
    }
  }
};

GattServer::GattServer() : impl_(new Impl) {}
GattServer::~GattServer() = default;
bool GattServer::available() { return true; }
const char* GattServer::backend() { return "macOS"; }

bool GattServer::start(const std::string& adapter, const std::string& name, std::string* err) {
  stop();
  MacServer& s = impl_->server;
  err->clear();
  if (!bundle_has_bluetooth_usage()) {
    *err = "the application bundle needs NSBluetoothAlwaysUsageDescription in its Info.plist to use Bluetooth";
    return false;
  }
  (void)adapter;  // the Mac's built-in controller
  s.name = name.empty() ? "Furby" : name;
  impl_->delegate = send(reinterpret_cast<id>(delegate_class()), "alloc");
  {
    std::lock_guard<std::mutex> lk(s.mu);
    s.stop_flag = false;
    s.error.clear();
  }
  s.thread = std::thread([this] { impl_->run(); });
  bool up = false;
  for (int i = 0; i < 300; ++i) {  // CoreBluetooth reports the state asynchronously: 15 s at most
    {
      std::lock_guard<std::mutex> lk(s.mu);
      if (s.is_running || !s.error.empty()) {
        up = s.is_running;
        break;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (!up) {
    {
      std::lock_guard<std::mutex> lk(s.mu);
      *err = s.error.empty() ? "the Bluetooth server did not come up" : s.error;
    }
    stop();  // lock released: joining must not wait on us
    return false;
  }
  // The advertisement is out; -isAdvertising turns YES a moment later (once CoreBluetooth's main queue ran
  // again), so give it that moment before answering.
  for (int i = 0; i < 100 && up && !send_bool(s.manager, "isAdvertising"); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  s.address = controller_address();
  std::printf("Bluetooth LE server on macOS: advertising the Fluff service as \"%s\"%s\n", s.name.c_str(),
              s.address.empty() ? "" : (", from " + s.address).c_str());
  return true;
}

void GattServer::stop() {
  if (!impl_) return;
  MacServer& s = impl_->server;
  {
    std::lock_guard<std::mutex> lk(s.mu);
    s.stop_flag = true;
  }
  if (s.thread.joinable()) s.thread.join();  // run() tears the manager down on its way out
}

bool GattServer::running() const {
  if (!impl_) return false;
  std::lock_guard<std::mutex> lk(impl_->server.mu);
  return impl_->server.is_running;
}

std::string GattServer::status() const {
  if (!impl_) return "stopped";
  const MacServer& s = impl_->server;
  std::string err;
  bool running = false;
  int subs = 0;
  {
    std::lock_guard<std::mutex> lk(s.mu);
    err = s.error;
    running = s.is_running;
    for (bool n : s.notifying) subs += n;
  }
  if (!err.empty()) return "failed: " + err;
  const std::string who = "\"" + s.name + "\"" + (s.address.empty() ? "" : " (" + s.address + ")");
  // The Mac advertises under its own name (the Bluetooth stack owns it); CoreBluetooth finds the service by UUID.
  if (!running) return "advertising as " + who;
  if (subs == 0) return "advertising as " + who + ": no app connected";
  return "advertising as " + who + ", " + std::to_string(subs) + (subs == 1 ? " subscription" : " subscriptions");
}

std::vector<GattServer::Event> GattServer::drain() {
  std::vector<Event> v;
  if (!impl_) return v;
  MacServer& s = impl_->server;
  std::lock_guard<std::mutex> lk(s.mu);
  v.assign(s.events.begin(), s.events.end());
  s.events.clear();
  return v;
}

void GattServer::notify(Char ch, const std::vector<uint8_t>& value) {
  if (!impl_) return;
  MacServer& s = impl_->server;
  size_t i = kNumChars;
  for (size_t k = 0; k < kNumChars; ++k)
    if (kChars[k].id == ch) i = k;
  if (i == kNumChars || !(kChars[i].props & CBCharacteristicPropertyNotify)) return;
  id c = nil;
  {
    std::lock_guard<std::mutex> lk(s.mu);
    s.value[i] = value;  // also what a later read gets
    if (!s.notifying[i]) return;
    c = s.chars[i];  // made on the queue before an app could subscribe, so stable from here
  }
  // The manager's queue is serial: notifications leave in this order. When its buffer for the subscriber
  // is full (-updateValue:... returns NO) the packet is dropped, as a real nRF does when it is busy.
  send(s.manager, "updateValue:forCharacteristic:onSubscribedCentrals:", data_of(value), c, (id)nil);
}
#endif

}  // namespace furby::ble
