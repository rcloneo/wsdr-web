// SPDX-License-Identifier: GPL-2.0-only
// wsdr-webd: minimal authenticated HTTP/WebSocket management service for wifi-sdr (wsdrcore).
// Built as an extra target inside the wsdr-studio source tree so it inherits wsdrcore's
// include paths (receiver.h, stream88xx.h, usbmode.h, logger.h) and pinned devourer submodule.
//
// Design goals (Debian 13 x86_64 / 2 GB RAM, headless, USB 3):
//   - one process, no GUI, no SoapySDR, no IQ written to disk
//   - bearer token for HTTP API, short-lived one-shot ticket for WebSocket
//   - stream thread only copies banks into a preallocated pool; DSP runs on its own thread
//   - spectrum rows (~4 Hz, ~256 bins) are the only continuous data sent to browsers
//
// Command protocol (HTTP POST /api/cmd or WebSocket text frame):
//   {"cmd":"open","pid":45874,"freq":5800e6,"rate_sel":1,"gain_db":20,"usb3":true}
//   {"cmd":"set", "freq":5760e6,"rate_sel":2,"gain_db":25}
//   {"cmd":"sweep","centres":[5650e6,5690e6,5730e6],"dwell_ms":280,"gap_ms":0}
//   {"cmd":"close"}
//   {"cmd":"status"}
// Events (WebSocket text): {"type":"ack"|"error"|"status"|"spectrum"|"notice", ...}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <libusb-1.0/libusb.h>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include "logger.h"
#include "receiver.h"
#include "stream88xx.h"
#include "usbmode.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

// Upstream wsdrcore/devourer write per-bank diagnostics directly to stderr
// (stream88xx.cpp uses fprintf(stderr, ...)), bypassing Logger::set_level().
// Under USB 3 link stress this floods journald with thousands of lines/s.
// By default fd 2 is redirected to /dev/null and our own diagnostics go to a
// dup'd descriptor (g_diag); --upstream-log restores the upstream output.
std::FILE *g_diag = stderr;

constexpr float kPi = 3.14159265358979323846f;
constexpr size_t kBankBytes = 65536;   // 8192 LA words * 8 bytes
constexpr size_t kPoolSlots = 128;     // 8 MiB preallocated, never grows on the stream thread
constexpr int kFftN = 256;             // 256-point radix-2 FFT (same as upstream web/wsdr_web.cpp)

std::string hex_random(size_t bytes) {
  std::random_device rd;
  std::mt19937_64 gen(static_cast<uint64_t>(rd()) << 32 ^ rd());
  std::ostringstream o;
  for (size_t i = 0; i < bytes; i++)
    o << std::hex << std::setw(2) << std::setfill('0') << (gen() & 0xff);
  return o.str();
}

bool same_secret(const std::string &a, const std::string &b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); i++) diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
  return diff == 0;
}

std::string param(beast::string_view list, const std::string &key) {
  for (size_t i = 0; i <= list.size();) {
    size_t e = list.find('&', i);
    if (e == beast::string_view::npos) e = list.size();
    auto kv = list.substr(i, e - i);
    if (kv.size() > key.size() && kv.substr(0, key.size()) == key && kv[key.size()] == '=')
      return std::string(kv.substr(key.size() + 1));
    i = e + 1;
  }
  return {};
}

std::string query(beast::string_view target) {
  const auto q = target.find('?');
  return q == beast::string_view::npos ? std::string() : std::string(target.substr(q + 1));
}

std::string esc(std::string s) {
  for (char &c : s)
    if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) c = ' ';
  return s;
}

// Radix-2 FFT, in-place, no external FFT library.
void fft(std::complex<float> *x) {
  for (int i = 1, j = 0; i < kFftN; i++) {
    int bit = kFftN >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) std::swap(x[i], x[j]);
  }
  for (int len = 2; len <= kFftN; len <<= 1) {
    const float a = -2.f * kPi / static_cast<float>(len);
    const std::complex<float> w(std::cos(a), std::sin(a));
    for (int i = 0; i < kFftN; i += len) {
      std::complex<float> v(1, 0);
      for (int k = 0; k < len / 2; k++) {
        const auto u = x[i + k], t = x[i + k + len / 2] * v;
        x[i + k] = u + t;
        x[i + k + len / 2] = u - t;
        v *= w;
      }
    }
  }
}

struct Options {
  std::string bind = "0.0.0.0";
  uint16_t port = 8080;
  std::string web_root = "/opt/wsdr-webd/web";
  std::string token;
  std::vector<std::string> allow_hosts;
  std::vector<std::string> allow_origins;  // e.g. https://sdr.example.lan when behind TLS reverse proxy
  uint16_t pid = wsdr::kPid8812bu;
  double freq = 5800e6;
  int rate_sel = 1;
  int depth = 512;       // posted bulk-IN URBs (~16 KiB each); 512 = 8 MiB, fits in 16 MiB usbfs budget
  bool usb3 = true;
  bool auto_open = true;
  bool upstream_log = false;
};

// Enumerate Realtek adapters (including OEM aliases) with their bus/port path and link speed.
// Mirrors wsdr-studio's DeviceInfo scan so request_usb3() gets the concrete bus/port it requires.
struct UsbDevInfo {
  int bus = -1;
  std::string port;
  int speed = 0;  // LIBUSB_SPEED_*
  int devnum = 0;
};

std::string usb_port_path(libusb_device *d) {
  uint8_t p[8];
  const int n = libusb_get_port_numbers(d, p, sizeof p);
  std::string s;
  for (int i = 0; i < n; i++) {
    if (i) s += '.';
    s += std::to_string(p[i]);
  }
  return s;
}

std::string usb_dev_key(const UsbDevInfo &d) {
  return std::to_string(d.bus) + "-" + d.port + "#" + std::to_string(d.devnum);
}

std::vector<UsbDevInfo> scan_usb(uint16_t pid) {
  std::vector<UsbDevInfo> out;
  libusb_context *ctx = nullptr;
  if (libusb_init(&ctx) != 0) return out;
  libusb_device **list = nullptr;
  const ssize_t n = libusb_get_device_list(ctx, &list);
  if (n > 0) {
    for (ssize_t i = 0; i < n; i++) {
      libusb_device_descriptor dd{};
      if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
      if (wsdr::realtek_pid(dd.idVendor, dd.idProduct) != pid) continue;
      UsbDevInfo d;
      d.bus = libusb_get_bus_number(list[i]);
      d.port = usb_port_path(list[i]);
      d.speed = libusb_get_device_speed(list[i]);
      d.devnum = libusb_get_device_address(list[i]);
      out.push_back(std::move(d));
    }
  }
  libusb_free_device_list(list, 1);
  libusb_exit(ctx);
  return out;
}

struct BankSlot {
  std::array<uint8_t, kBankBytes> data{};
  wsdr::BankMeta meta{};
};

struct Cmd {
  json req;
  std::function<void(const json &)> reply;
};

class Service;

class WsSession : public std::enable_shared_from_this<WsSession> {
 public:
  explicit WsSession(tcp::socket &&s, Service &srv)
      : _ws(std::move(s)), _srv(srv) {}

  // Definitions follow Service (they call Service methods).
  void accept(http::request<http::string_body> &&req);
  void send(std::string text);
  void close();

 private:
  void read();
  void write();

  websocket::stream<beast::tcp_stream> _ws;
  Service &_srv;
  beast::flat_buffer _buf;
  std::deque<std::string> _q;
  bool _writing = false, _closed = false;
};

class HttpSession : public std::enable_shared_from_this<HttpSession> {
 public:
  HttpSession(tcp::socket &&s, Service &srv) : _stream(std::move(s)), _srv(srv) {}
  void run() { read(); }

 private:
  void read() {
    _req = {};
    _stream.expires_after(std::chrono::seconds(30));
    http::async_read(_stream, _buf, _req, [self = shared_from_this()](beast::error_code ec, size_t) {
      if (ec) return;
      self->handle();
    });
  }

  void reply(http::response<http::string_body> &&res) {
    res.set(http::field::cache_control, "no-store");
    res.set("X-Content-Type-Options", "nosniff");
    res.keep_alive(_req.keep_alive());
    res.prepare_payload();
    auto sp = std::make_shared<http::response<http::string_body>>(std::move(res));
    http::async_write(_stream, *sp, [self = shared_from_this(), sp](beast::error_code ec, size_t) {
      if (ec || !sp->keep_alive()) {
        beast::error_code ignored;
        self->_stream.socket().shutdown(tcp::socket::shutdown_send, ignored);
        return;
      }
      self->read();
    });
  }

  void text(http::status st, std::string body, const char *type = "text/plain") {
    http::response<http::string_body> res{st, _req.version()};
    res.set(http::field::content_type, type);
    if (_req.method() != http::verb::head) res.body() = std::move(body);
    reply(std::move(res));
  }

  void handle();
  void async_cmd(json c);

  beast::tcp_stream _stream;
  Service &_srv;
  beast::flat_buffer _buf;
  http::request<http::string_body> _req;
};

class Service {
 public:
  explicit Service(net::io_context &io, Options o)
      : _io(io), _o(std::move(o)) {
    _rx = std::make_unique<wsdr::Receiver>(std::make_shared<Logger>());
    _pool.reserve(kPoolSlots);
    for (size_t i = 0; i < kPoolSlots; i++) {
      _pool.push_back(std::make_unique<BankSlot>());
      _free.push_back(_pool.back().get());
    }
    _cmd = std::thread([this] { cmd_loop(); });
    _dsp = std::thread([this] { dsp_loop(); });
  }

  ~Service() {
    _stop = true;
    _rcv.notify_all();
    _cv.notify_all();
    if (_dsp.joinable()) _dsp.join();
    if (_cmd.joinable()) _cmd.join();
    if (_rx) {
      try { _rx->stop(); _rx->close(); } catch (...) {}
    }
  }

  const Options &options() const { return _o; }
  net::io_context &io() { return _io; }

  bool host_ok(beast::string_view host) const {
    if (_o.allow_hosts.empty()) return true;  // auth token is the real boundary
    const std::string h(host);
    for (const auto &a : _o.allow_hosts) if (h == a) return true;
    return false;
  }

  // Reject cross-origin browser requests; non-browser clients (curl/scripts) send no Origin.
  bool origin_ok(beast::string_view origin, beast::string_view host) const {
    if (origin.empty()) return true;
    const std::string o(origin), h(host);
    if (o == "http://" + h || o == "https://" + h) return true;
    for (const auto &a : _o.allow_origins) if (o == a) return true;
    return false;
  }

  bool bearer_ok(const http::request<http::string_body> &req) const {
    auto auth = req[http::field::authorization];
    constexpr const char *p = "Bearer ";
    if (auth.size() <= std::strlen(p)) return false;
    if (std::string(auth.substr(0, std::strlen(p))) != p) return false;
    return same_secret(std::string(auth.substr(std::strlen(p))), _o.token);
  }

  std::string new_ticket() {
    std::lock_guard l(_tm);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = _tickets.begin(); it != _tickets.end();)
      if (now - it->second > std::chrono::seconds(60)) it = _tickets.erase(it);
      else ++it;
    const std::string t = hex_random(16);
    _tickets[t] = now;
    return t;
  }

  bool take_ticket(const std::string &t) {
    std::lock_guard l(_tm);
    auto it = _tickets.find(t);
    if (it == _tickets.end()) return false;
    const bool fresh = std::chrono::steady_clock::now() - it->second <= std::chrono::seconds(60);
    _tickets.erase(it);  // single use
    return fresh;
  }

  void submit(json req, std::function<void(const json &)> reply) {
    {
      std::lock_guard l(_cm);
      _q.push_back(Cmd{std::move(req), std::move(reply)});
    }
    _cv.notify_one();
  }

  bool on_ws_open(const std::shared_ptr<WsSession> &c) {
    {
      std::lock_guard l(_wm);
      if (_ws.size() >= 8) return false;
      _ws.insert(c);
    }
    emit(json{{"type", "status"}}.dump());
    return true;
  }

  void on_ws_close(const WsSession *c) {
    std::lock_guard l(_wm);
    for (auto it = _ws.begin(); it != _ws.end();)
      if (it->get() == c) it = _ws.erase(it);
      else ++it;
  }

  void on_ws_text(const std::string &s, std::function<void(const json &)> reply) {
    json c = json::parse(s, nullptr, false);
    if (!c.is_object() || !c.contains("cmd") || !c["cmd"].is_string()) {
      reply(json{{"type", "error"}, {"kind", "bad_request"}, {"msg", "cmd must be a string"}});
      return;
    }
    submit(std::move(c), std::move(reply));
  }

  void emit(std::string text) {
    std::set<std::shared_ptr<WsSession>> cs;
    {
      std::lock_guard l(_wm);
      cs = _ws;
    }
    net::post(_io, [cs = std::move(cs), text = std::move(text)] {
      for (auto &c : cs) c->send(text);
    });
  }

  // Called on the stream thread: copy only, no allocation, no DSP.
  void on_bank(const uint8_t *b, size_t n, const wsdr::BankMeta &m) {
    if (m.stale || n != kBankBytes) return;
    BankSlot *slot = nullptr;
    {
      std::lock_guard l(_rm);
      if (!_free.empty()) {
        slot = _free.front();
        _free.pop_front();
      } else if (!_ready.empty()) {
        slot = _ready.front();
        _ready.pop_front();  // overwrite the oldest unprocessed bank
      } else {
        return;  // pool exhausted: drop this bank; never call front() on an empty deque
      }
      std::memcpy(slot->data.data(), b, n);
      slot->meta = m;
      _ready.push_back(slot);
    }
    _rcv.notify_one();
  }

 private:
  json caps_json() const {
    const auto c = _rx->caps();
    return {{"type", "status"},
            {"open", _rx->is_open()},
            {"chip", esc(c.chip)},
            {"mac", esc(c.mac)},
            {"superspeed", c.superspeed},
            {"min_rate_sel", c.min_rate_sel},
            {"paths", c.paths},
            {"gain_max", c.gain_max}};
  }

  json status_json() const {
    const auto s = _rx->status();
    const auto r = _rx->settings();
    json j = caps_json();
    j["state"] = wsdr::rx_state_name(s.state);
    j["gave_up"] = wsdr::rx_gave_up_name(s.gave_up);
    j["error"] = esc(s.error);
    j["last_fault"] = esc(s.last_fault);
    j["banks"] = s.banks;
    j["restarts"] = s.restarts;
    j["drops"] = s.drops;
    j["stale"] = s.stale;
    j["rxdma_stalls"] = s.rxdma_stalls;
    j["rxdma_pulses"] = s.rxdma_pulses;
    j["start_retries"] = s.start_retries;
    j["ship_max_us"] = s.ship_max_us;
    j["gapped"] = s.gapped;
    j["freq"] = r.freq;
    j["rate_sel"] = r.rate_sel;
    j["depth"] = r.depth;
    j["fs"] = wsdr::Receiver::rate_of(r.rate_sel);
    j["gain_db"] = r.gain_db;
    j["agc"] = r.agc;
    j["allow_gapped"] = r.allow_gapped;
    j["sweeping"] = _rx->sweeping();
    return j;
  }

  // Resolve the concrete (bus, port), switch an 8812BU from USB 2 to USB 3, and wait for
  // SuperSpeed re-enumeration (bus/port can change on xHCI). Mirrors Engine::open_adapter().
  bool ensure_usb3(uint16_t pid, int &bus, std::string &port, bool usb3, std::string &err) {
    if (!usb3 || pid != wsdr::kPid8812bu) return true;

    // request_usb3() matches an exact bus and port path, so resolve them first.
    std::vector<UsbDevInfo> devs;
    const UsbDevInfo *found = nullptr;
    for (int attempt = 0; attempt < 12 && !found; attempt++) {
      devs = scan_usb(pid);
      for (const auto &d : devs)
        if ((bus < 0 || d.bus == bus) && (port.empty() || d.port == port)) {
          found = &d;
          break;
        }
      if (!found) std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (!found) {
      err = "adapter not found";
      return false;
    }
    bus = found->bus;
    port = found->port;
    if (found->speed >= LIBUSB_SPEED_SUPER) return true;

    std::set<std::string> before;
    for (const auto &d : devs) before.insert(usb_dev_key(d));

    std::string detail;
    const auto sw = wsdr::request_usb3(pid, bus, port, &detail);
    if (sw == wsdr::Usb3Switch::Failed) {
      err = esc(detail);
      return false;
    }
    if (sw != wsdr::Usb3Switch::Requested) return true;  // NotNeeded / Unsupported / AlreadyTried

    emit(json{{"type", "notice"}, {"text", "Switching the 8812BU to USB 3; waiting for re-enumeration"}}.dump());
    for (int i = 0; i < 40; i++) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const auto now = scan_usb(pid);
      bool usb2_same = false;
      for (const auto &d : now) {
        const std::string key = usb_dev_key(d);
        if (before.count(key)) continue;
        if (d.speed >= LIBUSB_SPEED_SUPER) {
          bus = d.bus;
          port = d.port;
          return true;
        }
        if (d.bus == bus && d.port == port) usb2_same = true;
      }
      if (usb2_same) {
        emit(json{{"type", "notice"}, {"text", "The 8812BU stayed at USB 2: this port or cable may not carry USB 3"}}.dump());
        return true;
      }
    }
    err = "the 8812BU did not come back after the USB 3 switch; replug it";
    return false;
  }

  json do_open(const json &c) {
    const uint16_t pid = c.value("pid", static_cast<int>(_o.pid));
    if (pid != wsdr::kPid8812bu && !wsdr::jaguar3_pid(pid) && !wsdr::mt_pid(pid))
      return {{"type", "error"}, {"kind", "bad_request"}, {"msg", "unsupported pid"}};
    int bus = c.value("bus", -1);
    std::string port = c.value("port", std::string());
    const bool usb3 = c.value("usb3", _o.usb3);

    _rx->stop();
    _rx->close();
    _rx = std::make_unique<wsdr::Receiver>(std::make_shared<Logger>());

    if (usb3) {
      std::string err;
      if (!ensure_usb3(pid, bus, port, usb3, err))
        return {{"type", "error"}, {"kind", "usb3"}, {"msg", err}};
    }

    wsdr::RxSettings s;
    s.freq = c.value("freq", _o.freq);
    s.rate_sel = c.value("rate_sel", _o.rate_sel);
    s.gain_db = c.value("gain_db", 20.0);
    s.agc = c.value("agc", false);
    s.allow_gapped = c.value("allow_gapped", false);
    s.depth = c.value("depth", _o.depth);
    if (s.freq < 2.3e9 || s.freq > 6.2e9)
      return {{"type", "error"}, {"kind", "bad_request"}, {"msg", "freq must be 2.3e9..6.2e9"}};
    if (s.rate_sel < 0 || s.rate_sel > 5)
      return {{"type", "error"}, {"kind", "bad_request"}, {"msg", "rate_sel must be 0..5"}};
    if (s.depth < 0 || s.depth > 1024)
      return {{"type", "error"}, {"kind", "bad_request"}, {"msg", "depth must be 0..1024"}};

    // Retry briefly after a USB 3 switch (device re-enumerates and udev sets permissions).
    bool opened = false;
    for (int attempt = 0; attempt < 32; attempt++) {
      try {
        _rx->open(pid, s, bus, port);
        opened = true;
        break;
      } catch (const wsdr::OpenError &e) {
        if (e.kind == wsdr::OpenError::NotFound && usb3 && attempt < 31) {
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
          continue;
        }
        return {{"type", "error"}, {"kind", "open"}, {"msg", esc(e.what())}};
      } catch (const std::exception &e) {
        return {{"type", "error"}, {"kind", "bringup"}, {"msg", esc(e.what())}};
      }
    }
    if (!opened) return {{"type", "error"}, {"kind", "open"}, {"msg", "adapter did not reappear after USB 3 switch"}};

    _rx->start([this](const uint8_t *b, size_t n, const wsdr::BankMeta &m) { on_bank(b, n, m); });
    emit(status_json().dump());
    auto r = status_json();
    r["type"] = "ack";
    r["cmd"] = "open";
    return r;
  }

  json do_set(const json &c) {
    if (!_rx->is_open())
      return {{"type", "error"}, {"kind", "closed"}, {"msg", "adapter is not open"}};
    auto s = _rx->settings();
    if (c.contains("freq")) s.freq = c["freq"].get<double>();
    if (c.contains("rate_sel")) s.rate_sel = c["rate_sel"].get<int>();
    if (c.contains("gain_db")) s.gain_db = c["gain_db"].get<double>();
    if (c.contains("agc")) s.agc = c["agc"].get<bool>();
    if (c.contains("allow_gapped")) s.allow_gapped = c["allow_gapped"].get<bool>();
    if (c.contains("depth")) s.depth = c["depth"].get<int>();
    if (s.freq < 2.3e9 || s.freq > 6.2e9 || s.rate_sel < 0 || s.rate_sel > 5 || s.depth < 0 || s.depth > 1024)
      return {{"type", "error"}, {"kind", "bad_request"}, {"msg", "freq, rate_sel or depth out of range"}};
    _rx->set(s);
    emit(status_json().dump());
    return {{"type", "ack"}, {"cmd", "set"}};
  }

  json do_sweep(const json &c) {
    if (!_rx->is_open())
      return {{"type", "error"}, {"kind", "closed"}, {"msg", "adapter is not open"}};
    std::vector<double> centres;
    if (c.contains("centres") && c["centres"].is_array())
      for (const auto &x : c["centres"]) centres.push_back(x.get<double>());
    const double dwell = c.value("dwell_ms", 280) / 1000.0;
    const double gap = c.value("gap_ms", 0) / 1000.0;
    _rx->sweep(centres, std::max(dwell, 0.05), std::max(gap, 0.0));
    emit(status_json().dump());
    return {{"type", "ack"}, {"cmd", "sweep"}, {"steps", centres.size()}};
  }

  json handle_cmd(const json &c) {
    const std::string cmd = c.value("cmd", std::string());
    json r;
    if (cmd == "open") r = do_open(c);
    else if (cmd == "set") r = do_set(c);
    else if (cmd == "sweep") r = do_sweep(c);
    else if (cmd == "close") {
      _rx->stop();
      _rx->close();
      emit(status_json().dump());
      r = {{"type", "ack"}, {"cmd", "close"}};
    } else if (cmd == "status") {
      r = status_json();
      r["type"] = "ack";
    } else {
      r = {{"type", "error"}, {"kind", "bad_request"}, {"msg", "unknown cmd"}};
    }
    if (c.contains("id")) r["id"] = c["id"];
    return r;
  }

  void cmd_loop() {
    for (;;) {
      Cmd item;
      {
        std::unique_lock l(_cm);
        _cv.wait(l, [this] { return _stop.load() || !_q.empty(); });
        if (_stop && _q.empty()) return;
        item = std::move(_q.front());
        _q.pop_front();
      }
      const json r = handle_cmd(item.req);
      if (item.reply) net::post(_io, [reply = std::move(item.reply), r] { reply(r); });
    }
  }

  void dsp_loop() {
    std::vector<float> acc(kFftN, 0.f);
    int n_banks = 0;
    double fs = 0, centre = 0;
    auto last_emit = std::chrono::steady_clock::now();
    for (;;) {
      std::deque<BankSlot *> batch;
      {
        std::unique_lock l(_rm);
        // Return slots promptly: at 40 MS/s a bank arrives every ~0.2 ms, so blocking
        // here for 250 ms would exhaust even a 128-slot pool and stall the stream thread.
        _rcv.wait(l, [this] { return _stop.load() || !_ready.empty(); });
        if (_ready.empty()) {
          if (_stop) return;
          continue;
        }
        batch.swap(_ready);
      }
      // Process before returning slots to the free list: the stream thread may reuse them immediately.
      for (auto *slot : batch) {
        // Every 8th bank keeps DSP cost negligible (~0.5 ms per 250 ms at 40 MS/s).
        if ((slot->meta.seq & 7) != 0) continue;
        std::complex<float> x[kFftN];
        for (int i = 0; i < kFftN; i++) {
          uint64_t w;
          std::memcpy(&w, slot->data.data() + 8 * i, 8);
          const float win = 0.5f - 0.5f * std::cos(2.f * kPi * i / kFftN);
          x[i] = std::complex<float>(static_cast<float>(wsdr::la_i(w)), static_cast<float>(wsdr::la_q(w))) * win;
        }
        fft(x);
        for (int i = 0; i < kFftN; i++) acc[i] += std::norm(x[i]);
        n_banks++;
        fs = slot->meta.fs;
        centre = slot->meta.centre_hz + slot->meta.shift_hz;
      }
      {
        std::lock_guard l(_rm);
        for (auto *b : batch) _free.push_back(b);
      }
      const auto now = std::chrono::steady_clock::now();
      if (n_banks > 0 && now - last_emit >= std::chrono::milliseconds(250)) {
        emit(make_spectrum(acc, n_banks, fs, centre));
        std::fill(acc.begin(), acc.end(), 0.f);
        n_banks = 0;
        last_emit = now;
      }
      if (_stop) return;
    }
  }

  static std::string make_spectrum(const std::vector<float> &acc, int n, double fs, double centre) {
    // Reorder FFT bins so index 0 is the lowest frequency (centre - fs/2).
    std::ostringstream o;
    o << "{\"type\":\"spectrum\",\"f0\":" << std::fixed << std::setprecision(0) << (centre - fs / 2)
      << ",\"df\":" << std::setprecision(1) << (fs / kFftN) << ",\"db\":[";
    for (int i = 0; i < kFftN; i++) {
      const float v = acc[(i + kFftN / 2) % kFftN] / static_cast<float>(n);
      if (i) o << ',';
      o << std::setprecision(1) << (10.f * std::log10(v + 1e-3f));
    }
    o << "]}";
    return o.str();
  }

  net::io_context &_io;
  Options _o;
  std::unique_ptr<wsdr::Receiver> _rx;

  std::mutex _rm;
  std::condition_variable _rcv;
  std::vector<std::unique_ptr<BankSlot>> _pool;
  std::deque<BankSlot *> _free, _ready;

  std::mutex _cm;
  std::condition_variable _cv;
  std::deque<Cmd> _q;
  std::thread _cmd, _dsp;
  std::atomic<bool> _stop{false};

  std::mutex _wm;
  std::set<std::shared_ptr<WsSession>> _ws;
  std::mutex _tm;
  std::map<std::string, std::chrono::steady_clock::time_point> _tickets;
};

void WsSession::accept(http::request<http::string_body> &&req) {
  _ws.set_option(websocket::stream_base::timeout::suggested(beast::role_type::server));
  beast::error_code ec;
  _ws.next_layer().socket().set_option(net::socket_base::send_buffer_size(256 * 1024), ec);
  _ws.next_layer().socket().set_option(net::ip::tcp::no_delay(true), ec);
  _ws.read_message_max(16 * 1024);
  _ws.async_accept(req, [self = shared_from_this()](beast::error_code e) {
    if (e) return;
    if (!self->_srv.on_ws_open(self)) return self->close();
    self->read();
  });
}

void WsSession::send(std::string text) {
  if (_closed) return;
  if (_q.size() >= 32) {  // slow client: drop oldest spectrum row, keep control messages
    if (!_q.empty() && _q.front().find("\"type\":\"spectrum\"") != std::string::npos) _q.pop_front();
    else return close();
  }
  _q.push_back(std::move(text));
  if (!_writing) write();
}

void WsSession::close() {
  if (_closed) return;
  _closed = true;
  beast::error_code ignored;
  _ws.next_layer().socket().close(ignored);
  _srv.on_ws_close(this);
}

void WsSession::read() {
  _ws.async_read(_buf, [self = shared_from_this()](beast::error_code ec, size_t) {
    if (ec) return self->close();
    if (self->_ws.got_text()) {
      const std::string s = beast::buffers_to_string(self->_buf.data());
      self->_srv.on_ws_text(s, [weak = std::weak_ptr<WsSession>(self)](const json &r) {
        if (auto p = weak.lock()) p->send(r.dump());
      });
    }
    self->_buf.consume(self->_buf.size());
    self->read();
  });
}

void WsSession::write() {
  _writing = true;
  auto msg = std::make_shared<std::string>(std::move(_q.front()));
  _q.pop_front();
  _ws.async_write(net::buffer(*msg), [self = shared_from_this(), msg](beast::error_code ec, size_t) {
    if (ec) return self->close();
    if (!self->_q.empty()) self->write();
    else self->_writing = false;
  });
}

void HttpSession::async_cmd(json c) {
  auto self = shared_from_this();
  _srv.submit(std::move(c), [self](const json &r) {
    net::post(self->_srv.io(), [self, body = r.dump()] {
      http::response<http::string_body> res{http::status::ok, self->_req.version()};
      res.set(http::field::content_type, "application/json");
      res.body() = body + "\n";
      self->reply(std::move(res));
    });
  });
}

void HttpSession::handle() {
  Service &srv = _srv;
  const auto &o = srv.options();
  const std::string target(_req.target());
  const std::string path = target.substr(0, target.find('?'));

  if (!srv.host_ok(_req[http::field::host]))
    return text(http::status::forbidden, "bad host\n");
  if (!srv.origin_ok(_req[http::field::origin], _req[http::field::host]))
    return text(http::status::forbidden, "bad origin\n");

  if (websocket::is_upgrade(_req)) {
    if (path != "/ws") return text(http::status::not_found, "not found\n");
    if (o.token.empty() || !srv.take_ticket(param(query(_req.target()), "ticket")))
      return text(http::status::forbidden, "forbidden\n");
    std::make_shared<WsSession>(_stream.release_socket(), _srv)->accept(std::move(_req));
    return;
  }

  // Unauthenticated liveness probe (no state, no control).
  if (path == "/api/health" && _req.method() == http::verb::get)
    return text(http::status::ok, "{\"app\":\"wsdr-webd\",\"protocol\":1}\n", "application/json");

  if (path.rfind("/api/", 0) == 0) {
    if (!srv.bearer_ok(_req)) return text(http::status::forbidden, "forbidden\n");
    if (path == "/api/ticket" && _req.method() == http::verb::post) {
      const std::string t = srv.new_ticket();
      return text(http::status::ok, "{\"ticket\":\"" + t + "\",\"ttl_s\":60}\n", "application/json");
    }
    if (path == "/api/cmd" && _req.method() == http::verb::post) {
      json c = json::parse(_req.body(), nullptr, false);
      if (!c.is_object() || !c.contains("cmd") || !c["cmd"].is_string() || _req.body().size() > 8192)
        return text(http::status::bad_request, "{\"error\":\"bad request\"}\n", "application/json");
      return async_cmd(std::move(c));
    }
    return text(http::status::not_found, "not found\n");
  }

  if (_req.method() != http::verb::get && _req.method() != http::verb::head)
    return text(http::status::method_not_allowed, "GET only\n");
  if (path.find("..") != std::string::npos || path.find('%') != std::string::npos ||
      path.find('\\') != std::string::npos || path.empty() || path[0] != '/')
    return text(http::status::bad_request, "bad path\n");
  const fs::path root = fs::weakly_canonical(o.web_root);
  fs::path file = fs::weakly_canonical(root / (path == "/" ? std::string("index.html") : path.substr(1)));
  const std::string rs = root.string() + "/";
  std::error_code ec;
  if (file.string().compare(0, rs.size(), rs) != 0 || !fs::is_regular_file(file, ec))
    return text(http::status::not_found, "not found\n");
  std::ifstream in(file, std::ios::binary);
  std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const char *type = file.extension() == ".html" ? "text/html; charset=utf-8"
                   : file.extension() == ".js" ? "text/javascript"
                   : file.extension() == ".css" ? "text/css"
                   : "application/octet-stream";
  return text(http::status::ok, std::move(body), type);
}

Options parse_args(int argc, char **argv) {
  Options o;
  auto val = [&](int &i) -> std::string { return i + 1 < argc ? argv[++i] : ""; };
  std::string token_file;
  for (int i = 1; i < argc; i++) {
    const std::string k = argv[i];
    if (k == "--bind") o.bind = val(i);
    else if (k == "--port") o.port = static_cast<uint16_t>(std::stoi(val(i)));
    else if (k == "--web") o.web_root = val(i);
    else if (k == "--token") o.token = val(i);
    else if (k == "--token-file") token_file = val(i);
    else if (k == "--allow-host") o.allow_hosts.push_back(val(i));
    else if (k == "--allow-origin") o.allow_origins.push_back(val(i));
    else if (k == "--pid") o.pid = static_cast<uint16_t>(std::stoul(val(i), nullptr, 0));
    else if (k == "--freq") o.freq = std::stod(val(i));
    else if (k == "--rate") o.rate_sel = std::stoi(val(i));
    else if (k == "--depth") o.depth = std::stoi(val(i));
    else if (k == "--no-usb3") o.usb3 = false;
    else if (k == "--no-auto-open") o.auto_open = false;
    else if (k == "--upstream-log") o.upstream_log = true;
    else if (k == "-h" || k == "--help") {
      std::fprintf(g_diag,
        "usage: wsdr-webd [--bind ADDR] [--port N] [--web DIR] [--token HEX | --token-file FILE]\n"
        "                 [--allow-host HOST[:PORT]] [--allow-origin ORIGIN] [--pid 0xb812] [--freq HZ] [--rate 0..5]\n"
        "                 [--depth 0..1024] [--no-usb3] [--no-auto-open] [--upstream-log]\n");
      std::exit(0);
    } else {
      std::fprintf(g_diag, "unknown option %s\n", k.c_str());
      std::exit(2);
    }
  }
  if (const char *e = std::getenv("WSDR_WEB_TOKEN"); e && *e && o.token.empty()) o.token = e;
  if (!token_file.empty()) {
    std::ifstream in(token_file);
    std::getline(in, o.token);
    while (!o.token.empty() && (o.token.back() == '\n' || o.token.back() == '\r')) o.token.pop_back();
  }
  if (o.token.size() < 16) {
    std::fprintf(g_diag, "wsdr-webd: a token of at least 16 characters is required (--token-file or WSDR_WEB_TOKEN)\n");
    std::exit(2);
  }
  const char *env_root = std::getenv("WSDR_WEB_ROOT");
  if (env_root && *env_root) o.web_root = env_root;
  if (o.depth < 0 || o.depth > 1024) {
    std::fprintf(g_diag, "wsdr-webd: --depth must be 0..1024\n");
    std::exit(2);
  }
  return o;
}

}  // namespace

int main(int argc, char **argv) {
  try {
    const Options o = parse_args(argc, argv);

    if (!o.upstream_log) {
      int saved = ::dup(2);
      if (saved >= 0) {
        if (std::FILE *f = ::fdopen(saved, "w")) {
          g_diag = f;
          std::setvbuf(g_diag, nullptr, _IOLBF, 0);
        } else {
          ::close(saved);
        }
      }
      int devnull = ::open("/dev/null", O_WRONLY);
      if (devnull >= 0) { ::dup2(devnull, 2); ::close(devnull); }
    }

    net::io_context io;
    Service srv(io, o);

    if (o.auto_open) {
      json c = {{"cmd", "open"}, {"pid", o.pid}, {"freq", o.freq},
                {"rate_sel", o.rate_sel}, {"usb3", o.usb3}};
      srv.submit(std::move(c), [](const json &r) {
        std::fprintf(g_diag, "wsdr-webd: auto open: %s\n", r.dump().c_str());
      });
    }

    beast::error_code ec;
    const tcp::endpoint ep(net::ip::make_address(o.bind), o.port);
    tcp::acceptor acc(io);
    acc.open(ep.protocol(), ec);
    if (!ec) acc.set_option(net::socket_base::reuse_address(true), ec);
    if (!ec) acc.bind(ep, ec);
    if (!ec) acc.listen(net::socket_base::max_listen_connections, ec);
    if (ec) {
      std::fprintf(g_diag, "wsdr-webd: listen %s:%u failed: %s\n", o.bind.c_str(), o.port, ec.message().c_str());
      return 1;
    }
    std::fprintf(g_diag, "wsdr-webd: listening on %s:%u (token configured, no IQ on disk, upstream log %s)\n",
                 o.bind.c_str(), o.port, o.upstream_log ? "on" : "off; --upstream-log to enable");

    std::function<void()> accept_next;
    accept_next = [&] {
      acc.async_accept([&](beast::error_code e, tcp::socket s) {
        if (!e) std::make_shared<HttpSession>(std::move(s), srv)->run();
        if (acc.is_open()) accept_next();
      });
    };
    accept_next();

    net::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](beast::error_code, int) { acc.close(); io.stop(); });
    io.run();
    return 0;
  } catch (const std::exception &e) {
    std::fprintf(g_diag, "wsdr-webd: %s\n", e.what());
    return 1;
  }
}
