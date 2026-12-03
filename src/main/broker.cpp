/*
  ____            _
 | __ ) _ __ ___ | | _____ _ __
 |  _ \| '__/ _ \| |/ / _ \ '__|
 | |_) | | | (_) |   <  __/ |
 |____/|_|  \___/|_|\_\___|_|

The broker executable. It redirects all messages from the frontend socket to
the backend socket.
The endpoints are defined in the settings file.

Author(s): Paolo Bosetti
*/
// clang-format off
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#endif
#include "../detail/broker_ipc.hpp"
#include "../detail/endpoint.hpp"
#include "../detail/fd_limit.hpp"
#include "../detail/socket_options.hpp"
#include "../detail/wire_format.hpp"
#include "../exec_path.hpp"
#include "../ini/remote_edit.hpp"
#include "../mads.hpp"
#include "../watcher.hpp"
#include "../curve.hpp"
#include "../detail/keypress.hpp"
#include "../service_discovery.hpp"
#include "../socket_monitor.hpp"
#include <array>
#include <atomic>
#include <deque>
#include <optional>
#include <csignal>
#include <cstring>
#include <cxxopts.hpp>
#include <filesystem>
#include <iomanip>
#include <fstream>
#include <memory>
#include <set>
#include <iostream>
#include <vector>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <rang.hpp>
#include <regex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <toml++/toml.hpp>
#include <zmq.hpp>
#include <zmq_addon.hpp>
#ifdef _WIN32
#include <iphlpapi.h>
#include <io.h>
#include <signal.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <sys/ioctl.h>
#include <termios.h>
#endif



#if defined(__linux__)
#include <linux/if.h>
#elif defined(__APPLE__)
#include <net/if.h>
#endif
// clang-format on

using namespace std::string_view_literals;
using namespace std;
using namespace cxxopts;
using namespace rang;
using namespace Mads;

/*
  _   _ _   _ _ _ _
 | | | | |_(_) (_) |_ _   _
 | | | | __| | | | __| | | |
 | |_| | |_| | | | |_| |_| |
  \___/ \__|_|_|_|\__|\__, |
                      |___/
*/

#ifdef _WIN32
void relaunch() {
  wchar_t path[MAX_PATH];
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  std::wstring cmd_line = GetCommandLineW();

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};

  std::wstring cmd_buffer = cmd_line;

  bool ok = CreateProcessW(path, cmd_buffer.data(), nullptr, nullptr, FALSE, 0,
                           nullptr, nullptr, &si, &pi);
  if (ok) {
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  }
}
#endif

map<string, string> list_ip() {
  map<string, string> result;
#ifdef _WIN32
  ULONG out_buf_len = sizeof(IP_ADAPTER_INFO);
  PIP_ADAPTER_INFO adapter_info =
      static_cast<PIP_ADAPTER_INFO>(malloc(out_buf_len));
  if (adapter_info == nullptr) {
    cerr << "Error allocating memory needed to call GetAdaptersInfo" << endl;
    return result;
  }

  DWORD ret = GetAdaptersInfo(adapter_info, &out_buf_len);
  if (ret == ERROR_BUFFER_OVERFLOW) {
    free(adapter_info);
    adapter_info = static_cast<PIP_ADAPTER_INFO>(malloc(out_buf_len));
    if (adapter_info == nullptr) {
      cerr << "Error allocating memory needed to call GetAdaptersInfo" << endl;
      return result;
    }
    ret = GetAdaptersInfo(adapter_info, &out_buf_len);
  }

  if (ret == NO_ERROR) {
    for (PIP_ADAPTER_INFO adapter = adapter_info; adapter != nullptr;
         adapter = adapter->Next) {
      result[std::to_string(adapter->Index)] =
          adapter->IpAddressList.IpAddress.String;
    }
  } else {
    cerr << "GetAdaptersInfo failed with error: " << ret << endl;
  }

  free(adapter_info);
#else
  struct ifaddrs *ptr_ifaddrs = nullptr;
  if (getifaddrs(&ptr_ifaddrs) != 0) {
    cerr << "`getifaddrs()` failed: " << strerror(errno) << endl;
    return result;
  }

  for (struct ifaddrs *ptr_entry = ptr_ifaddrs; ptr_entry != nullptr;
       ptr_entry = ptr_entry->ifa_next) {
    if (ptr_entry->ifa_addr == nullptr ||
        ptr_entry->ifa_addr->sa_family != AF_INET) {
      continue;
    }

    char buffer[INET_ADDRSTRLEN] = {0};
    auto *addr = reinterpret_cast<struct sockaddr_in *>(ptr_entry->ifa_addr);
    if (inet_ntop(AF_INET, &addr->sin_addr, buffer, sizeof(buffer)) !=
        nullptr) {
      result[ptr_entry->ifa_name] = buffer;
    }
  }

  freeifaddrs(ptr_ifaddrs);
#endif
  return result;
}

// Every URI an agent can fetch settings from: one tcp URI per local IPv4
// address (when the settings address is tcp with a concrete port), plus the
// ipc endpoint when one is bound.
map<string, string> settings_urls(string const &base_url,
                                  string const &ipc_url = "") {
  map<string, string> urls;
  auto ep = Mads::detail::parse_endpoint(base_url);
  if (ep && ep->port_number()) {
    auto ips = list_ip();
    for (const auto &[name, address] : ips) {
      urls[name] = "tcp://" + address + ":" + ep->port;
    }
  }
  if (!ipc_url.empty())
    urls["ipc"] = ipc_url;
  if (urls.empty())
    urls["settings"] = base_url;
  return urls;
}

void print_instructions() {
  cout << style::italic << "CTRL-C to immediate exit" << style::reset << endl;

  cout << fg::green
       << "Type P to pause, R to resume, I for information, Q to clean quit\n"
       << "N to show next IP address"
#ifndef _WIN32
       << ", X to restart and reload settings"
#endif
       << fg::reset << endl
       << endl;
}

string timestamp() {
  auto now = chrono::system_clock::now();
  auto in_time_t = chrono::system_clock::to_time_t(now);

  stringstream ss;
  ss << put_time(localtime(&in_time_t), "[%Y-%m-%d %H:%M:%S] ");
  return ss.str();
}

// The interactive dashboard. With stdout a terminal that understands VT
// sequences, mads-broker takes over the alternate screen and shows one frame
// that never scrolls:
//
//   header     MADS broker <version>, room, RUNNING/PAUSED, uptime
//   Endpoints  label/value pairs set by endpoint() next to the startup prints
//   Agents connect to   the settings URL cycled by N
//   Traffic    the proxy counters, toggled by the I key, sampled every second
//   Log        the last messages, filling the remaining rows
//   footer     the keys
//
// Redraw model: every event (a log message, a key, the 1 s tick() driven by
// the key loop) repaints the WHOLE frame from the data -- ESC[H, each row
// followed by ESC[K, ESC[J at the end, never a relative cursor move -- so
// anything stray written to the screen by another thread or by libzmq is
// painted over at the next redraw. The terminal size is queried at every
// draw and every row is cut to the width, counting UTF-8 code points of the
// visible text only (styling is kept apart in Seg::sgr), so nothing wraps.
//
// log(stream) keeps the shape of `cerr << ...`: `dashboard.log(cerr) << fg::red
// << "text" << endl;`. While the frame is up the text goes to the Log section
// (coloured by the first fg colour streamed) and is remembered, to be printed
// on the normal screen by hide(); otherwise -- daemon mode, startup, shutdown,
// plain fallback -- it is written to the real stream exactly as plain
// cout/cerr would be, and recorded too, so the Log section starts with the
// startup messages. The frame is only used for an interactive broker whose
// stdout is a VT-capable terminal (on Windows: VT processing is enabled, and
// the code page set to UTF-8); otherwise show() prints the key help once and
// everything stays plain.
//
// The terminal is restored (cursor, normal screen, input mode) by hide(), at
// exit() and on SIGINT/SIGTERM/SIGHUP, via leave_alt_screen(), which is
// async-signal-safe. shortcut: not on SIGABRT/SIGKILL, run `reset` then.
constexpr char LEAVE_ALT_SCREEN[] = "\x1b[?25h\x1b[?1049l";
std::atomic<bool> alt_screen_on{false};
#ifndef _WIN32
termios saved_termios;
#endif

void leave_alt_screen() noexcept {
  if (!alt_screen_on.exchange(false))
    return;
#ifdef _WIN32
  DWORD n;
  WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), LEAVE_ALT_SCREEN,
            sizeof(LEAVE_ALT_SCREEN) - 1, &n, nullptr);
#else
  tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
  if (::write(STDOUT_FILENO, LEAVE_ALT_SCREEN, sizeof(LEAVE_ALT_SCREEN) - 1) < 0) {
  }
#endif
}

#ifdef _WIN32
BOOL WINAPI leave_alt_screen_on_ctrl(DWORD) {
  leave_alt_screen();
  return FALSE; // default handling: terminate
}
#else
void leave_alt_screen_on_signal(int sig) {
  leave_alt_screen();
  std::signal(sig, SIG_DFL);
  std::raise(sig);
}
#endif

class Dashboard {
public:
  enum class Severity { Info, Ok, Warn, Error };

  // One settings URL of the frame: `url` plus the dim `kind` after it.
  struct Entry {
    string url, kind;
  };

  class Log {
  public:
    Log(Dashboard &dashboard, ostream &os)
        : _dashboard(dashboard), _os(os), _lock(dashboard._mutex),
          _capture(dashboard._active) {}
    ~Log() {
      if (!_capture)
        _os << flush;
      _dashboard.record(_buf.str(), _severity, _capture);
    }
    Log(const Log &) = delete;
    Log &operator=(const Log &) = delete;
    template <typename T> Log &operator<<(T const &value) {
      if constexpr (is_same_v<T, rang::fg>) {
        if (!_severity_set && value != rang::fg::reset) {
          _severity_set = true;
          _severity = value == rang::fg::red      ? Severity::Error
                      : value == rang::fg::yellow ? Severity::Warn
                      : value == rang::fg::green  ? Severity::Ok
                                                  : Severity::Info;
        }
      }
      if (!_capture)
        _os << value; // the real stream, with its colours
      _buf << value;  // not a terminal: rang adds no escape codes
      return *this;
    }
    Log &operator<<(ostream &(*manipulator)(ostream &)) {
      if (!_capture)
        _os << manipulator;
      _buf << manipulator;
      return *this;
    }

  private:
    Dashboard &_dashboard;
    ostream &_os;
    std::lock_guard<std::mutex> _lock;
    bool _capture;
    ostringstream _buf;
    Severity _severity = Severity::Info;
    bool _severity_set = false;
  };

  // `dashboard.log(cerr) << ... << endl;` -- takes effect when the full
  // expression ends.
  Log log(ostream &os) { return Log(*this, os); }

  void header(string version, string room) {
    std::lock_guard<std::mutex> lock(_mutex);
    _version = std::move(version);
    _room = std::move(room);
    draw();
  }

  // Adds or replaces a row of the Endpoints section.
  void endpoint(string label, string value) {
    std::lock_guard<std::mutex> lock(_mutex);
    for (auto &e : _endpoints)
      if (e.first == label) {
        e.second = std::move(value);
        draw();
        return;
      }
    _endpoints.emplace_back(std::move(label), std::move(value));
    draw();
  }

  // Takes over the screen, if stdout is a terminal that can take it.
  // `entries` (never empty) are the URLs N cycles through.
  void show(vector<Entry> entries) {
    std::lock_guard<std::mutex> lock(_mutex);
    _entries = std::move(entries);
    _current = 0;
    if (!enable_vt()) {
      print_instructions(); // plain fallback: the keys, once
      return;
    }
#ifndef _WIN32
    tcgetattr(STDIN_FILENO, &saved_termios);
    std::signal(SIGINT, leave_alt_screen_on_signal);
    std::signal(SIGTERM, leave_alt_screen_on_signal);
    std::signal(SIGHUP, leave_alt_screen_on_signal);
#else
    SetConsoleCtrlHandler(leave_alt_screen_on_ctrl, TRUE);
#endif
    std::atexit([] { leave_alt_screen(); });
    _active = true;
    alt_screen_on = true;
    cout << "\x1b[?1049h\x1b[?25l";
    draw();
  }

  // Gives the screen back and prints, on the normal one, what was logged
  // while the frame was up.
  void hide() {
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_active)
      return;
    _active = false;
    cout << flush;
    leave_alt_screen();
    for (auto const &line : _pending) {
      style_of(line.severity) << line.text << fg::reset << endl;
    }
    _pending.clear();
  }

  // N key: next settings URL.
  void next() {
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_entries.empty())
      _current = (_current + 1) % _entries.size();
    draw();
  }

  void paused(bool paused) {
    std::lock_guard<std::mutex> lock(_mutex);
    _paused = paused;
    draw();
  }

  // I key on the dashboard: shows or hides the Traffic section (sampled once
  // a second while shown, see the key loop). Returns the new state.
  bool toggle_traffic() {
    std::lock_guard<std::mutex> lock(_mutex);
    _show_traffic = !_show_traffic;
    if (!_show_traffic)
      _stats.reset();
    draw();
    return _show_traffic;
  }
  bool active() {
    std::lock_guard<std::mutex> lock(_mutex);
    return _active;
  }
  bool traffic_shown() {
    std::lock_guard<std::mutex> lock(_mutex);
    return _active && _show_traffic;
  }

  // The 8 counters of zmq_proxy_steerable(), in its order.
  void traffic(array<uint64_t, 8> const &stats) {
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_active) { // plain console: print the table, as the I key always did
      // Wide enough for a 20-digit uint64_t, so two large counters can
      // never run together into one unreadable number.
      constexpr int STAT_W = 22;
      cout << setw(13) << " " << style::bold << setw(STAT_W) << "FRONTEND"
           << setw(STAT_W) << "BACKEND" << style::reset << endl;
      cout << fg::green << setw(13) << "Messages in:" << setw(STAT_W)
           << stats[0] << setw(STAT_W) << stats[4] << fg::reset << endl;
      cout << fg::green << setw(13) << "Bytes in:" << setw(STAT_W) << stats[1]
           << setw(STAT_W) << stats[5] << fg::reset << endl;
      cout << fg::yellow << setw(13) << "Messages out:" << setw(STAT_W)
           << stats[2] << setw(STAT_W) << stats[6] << fg::reset << endl;
      cout << fg::yellow << setw(13) << "Bytes out:" << setw(STAT_W)
           << stats[3] << setw(STAT_W) << stats[7] << fg::reset << endl;
      return;
    }
    _stats = stats;
    _stats_time = timestamp();
    draw();
  }

  // Called by the key loop: repaints when the uptime second has changed.
  void tick() {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_active && chrono::duration_cast<chrono::seconds>(
                       chrono::steady_clock::now() - _started)
                           .count() != _drawn_second)
      draw();
  }

private:
  struct Line {
    Severity severity;
    string text;
  };
  // A piece of a row: visible text and the SGR sequence styling it.
  struct Seg {
    string text, sgr;
  };
  using Row = vector<Seg>;

  static constexpr size_t MAX_LINES = 200;
  static constexpr const char *BOLD = "\x1b[1m", *DIM = "\x1b[2m",
                              *RED = "\x1b[31m", *GREEN = "\x1b[32m",
                              *YELLOW = "\x1b[33m", *CYAN = "\x1b[36m";

  static ostream &style_of(Severity s) {
    switch (s) {
    case Severity::Error: cout << fg::red; break;
    case Severity::Warn: cout << fg::yellow; break;
    case Severity::Ok: cout << fg::green; break;
    default: break;
    }
    return cout;
  }

  // Mutex held (by the Log). Remembers the text, one entry per non-empty line.
  void record(string const &text, Severity severity, bool shown) {
    istringstream in(text);
    string line;
    while (getline(in, line)) {
      for (auto &c : line)
        if (c == '\r' || c == '\t')
          c = ' ';
      if (line.empty())
        continue;
      _lines.push_back({severity, line});
      if (_lines.size() > MAX_LINES)
        _lines.pop_front();
      if (shown)
        _pending.push_back({severity, line});
    }
    if (shown)
      draw();
  }

  static bool enable_vt() {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (!_isatty(_fileno(stdout)) || !GetConsoleMode(h, &mode) ||
        !SetConsoleMode(h, mode | ENABLE_PROCESSED_OUTPUT |
                               ENABLE_VIRTUAL_TERMINAL_PROCESSING))
      return false;
    SetConsoleOutputCP(CP_UTF8);
    return true;
#else
    const char *term = getenv("TERM");
    return isatty(STDOUT_FILENO) && term && string(term) != "dumb";
#endif
  }

  static void size(size_t &width, size_t &height) {
    width = 80;
    height = 24;
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) {
      width = info.srWindow.Right - info.srWindow.Left + 1;
      height = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
#else
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 &&
        ws.ws_row > 0) {
      width = ws.ws_col;
      height = ws.ws_row;
    }
#endif
  }

  // Number of code points of a UTF-8 string.
  static size_t cols(string const &s) {
    size_t n = 0;
    for (unsigned char c : s)
      n += (c & 0xC0) != 0x80;
    return n;
  }

  // The first `n` code points of `s`.
  static string head(string const &s, size_t n) {
    size_t i = 0;
    for (; i < s.size(); ++i)
      if (((unsigned char)s[i] & 0xC0) != 0x80 && n-- == 0)
        break;
    return s.substr(0, i);
  }

  // Row to terminal text, cut to `width` columns (with an ellipsis).
  static string render(Row const &row, size_t width) {
    string out;
    size_t room = width;
    for (auto const &seg : row) {
      if (room == 0)
        break;
      size_t n = cols(seg.text);
      string text = n <= room ? seg.text : head(seg.text, room - 1) + "…";
      room -= min(n, room);
      out += seg.sgr.empty() ? text : seg.sgr + text + "\x1b[0m";
    }
    return out;
  }

  static Row section(string const &title, size_t width) {
    string head = "── " + title + " ";
    return {{head + string_repeat("─", width > cols(head) ? width - cols(head) : 0),
             string(DIM) + CYAN}};
  }

  static string string_repeat(string const &s, size_t n) {
    string out;
    while (n-- > 0)
      out += s;
    return out;
  }

  static string clock(long long seconds) {
    char buf[32];
    snprintf(buf, sizeof buf, "%02lld:%02lld:%02lld", seconds / 3600,
             seconds / 60 % 60, seconds % 60);
    return buf;
  }

  // Mutex held. Paints the whole frame.
  void draw() {
    if (!_active)
      return;
    size_t width, height;
    size(width, height);
    const auto up = chrono::duration_cast<chrono::seconds>(
                        chrono::steady_clock::now() - _started)
                        .count();
    _drawn_second = up;

    vector<Row> rows;
    // header
    Row left{{" MADS broker " + _version, BOLD}};
    if (const char *fake = std::getenv("MADS_FAKE_VERSION"))
      left.push_back({"  MADS_FAKE_VERSION=" + string(fake), YELLOW});
    left.insert(left.end(), {
             {"  ·  room " + _room + "  ·  ", ""},
             {_paused ? "● PAUSED" : "● RUNNING",
              string(BOLD) + (_paused ? YELLOW : GREEN)}});
    string right = "uptime " + clock(up) + " ";
    size_t used = 0;
    for (auto const &s : left)
      used += cols(s.text);
    if (used + cols(right) < width)
      left.push_back({string(width - used - cols(right), ' ') + right, DIM});
    rows.push_back(left);

    rows.push_back(section("Endpoints", width));
    for (auto const &[label, value] : _endpoints) {
      string l = "  " + label;
      l.append(label.size() < 18 ? 18 - label.size() : 0, ' ');
      rows.push_back({{l, DIM}, {" " + value, ""}});
    }

    rows.push_back(section("Agents connect to", width));
    if (!_entries.empty()) {
      auto const &e = _entries[_current];
      Row r{{"  " + e.url, BOLD}};
      if (!e.kind.empty())
        r.push_back({" (" + e.kind + ")", DIM});
      r.push_back({"   N: next", DIM});
      rows.push_back(r);
    }

    if (_show_traffic) {
    rows.push_back(section(_stats ? "Traffic (" + _stats_time.substr(1, 19) + ")"
                                  : "Traffic",
                           width));
    if (!_stats) {
      rows.push_back({{"  sampling the proxy counters...", DIM}});
    } else {
      auto num = [](uint64_t v) {
        char b[32];
        snprintf(b, sizeof b, "%16llu", (unsigned long long)v);
        return string(b);
      };
      rows.push_back({{string(15, ' ') + "        FRONTEND         BACKEND", BOLD}});
      static const char *labels[] = {"Messages in:", "Bytes in:",
                                     "Messages out:", "Bytes out:"};
      for (int i = 0; i < 4; ++i) {
        string l = "  " + string(labels[i]);
        l.append(15 - min<size_t>(15, l.size()), ' ');
        rows.push_back({{l, i < 2 ? GREEN : YELLOW},
                        {num((*_stats)[i]) + num((*_stats)[i + 4]), ""}});
      }
    }
    } // _show_traffic

    rows.push_back(section("Log", width));
    Row footer{{" ", ""}};
    for (auto const &[key, what] : vector<pair<string, string>>{
             {"P", "pause"}, {"R", "resume"}, {"I", "traffic"}, {"N", "next URL"},
#ifndef _WIN32
             {"X", "restart & reload"},
#endif
             {"Q", "quit"}, {"Ctrl-C", "immediate exit"}}) {
      footer.push_back({key, BOLD});
      footer.push_back({" " + what + "  ", DIM});
    }
    const size_t log_rows = max<size_t>(3, height > rows.size() + 1 ? height - rows.size() - 1 : 0);
    for (size_t i = _lines.size() > log_rows ? _lines.size() - log_rows : 0;
         i < _lines.size(); ++i) {
      auto const &l = _lines[i];
      rows.push_back({{" " + l.text, l.severity == Severity::Error  ? RED
                                       : l.severity == Severity::Warn ? YELLOW
                                       : l.severity == Severity::Ok   ? GREEN
                                                                      : ""}});
    }
    // Never taller than the screen: the footer stays, the middle goes.
    if (rows.size() + 1 > height)
      rows.erase(rows.begin() + (height > 1 ? height - 1 : 0), rows.end());
    while (rows.size() + 1 < height)
      rows.push_back({});
    rows.push_back(footer);

    string frame = "\x1b[H";
    for (size_t i = 0; i < rows.size(); ++i)
      frame += render(rows[i], width) + "\x1b[K" + (i + 1 < rows.size() ? "\r\n" : "");
    cout << frame << "\x1b[J" << flush;
  }

  std::mutex _mutex;
  bool _active = false;
  string _version = LIB_VERSION, _room;
  vector<pair<string, string>> _endpoints;
  vector<Entry> _entries;
  size_t _current = 0;
  bool _paused = false;
  bool _show_traffic = false;
  optional<array<uint64_t, 8>> _stats;
  string _stats_time;
  deque<Line> _lines;    // for the Log section
  vector<Line> _pending; // shown on the frame, to print at hide()
  chrono::steady_clock::time_point _started = chrono::steady_clock::now();
  long long _drawn_second = -1;
};

Dashboard dashboard;

// (A local htonll() used to live here, for Linux only, where the platform
// headers do not provide one. Nothing byte-swaps the proxy statistics any
// more -- see the STATISTICS handler below -- so it has no callers left.)

// INVARIANT: the broker is payload-opaque. It forwards frames verbatim between
// the XSUB frontend and XPUB backend and never inspects, parses, or rewrites
// message payloads. This is what lets the wire payload format evolve (snappy,
// MsgPack, new compression — see REFACTOR.md §4.1 / MSGPACK.md) with zero broker
// changes. Do NOT add payload parsing here.
//
// `capture`, when given, is ZMQ_DEVELOPMENT.md §2.2's opt-in tap: it must be
// a PUB socket, never PULL/PAIR -- a failed send on the proxy's capture
// socket aborts zmq_proxy_steerable() entirely (libzmq's forward() does
// `rc = capture(...); if (rc < 0) return -1`), and PUB is the one socket type
// that drops silently instead of blocking or erroring.
void proxy(zmq::socket_t &frontend, zmq::socket_t &backend,
           zmq::socket_t &ctrl, zmq::socket_ref capture = zmq::socket_ref()) {
  zmq::proxy_steerable(frontend, backend, capture, ctrl);
}

// Send one steering command (TERMINATE/PAUSE/RESUME/STATISTICS) to the proxy
// and wait for its acknowledgement, which the REQ/REP pair requires before the
// next command can be sent.
zmq::multipart_t steer(zmq::socket_t &controller, std::string_view command) {
  controller.send(zmq::buffer(command), zmq::send_flags::none);
  zmq::multipart_t reply;
  reply.recv(controller);
  return reply;
}

// ZMQ_DEVELOPMENT.md §2.2: an opt-in, live view of which topics currently
// have subscribers, derived from the XPUB backend's subscription
// notifications and published as an ordinary MADS message on a new topic
// (SUBSCRIPTIONS_TOPIC) -- ready for `mads-echo :subscriptions` or a future `mads
// doctor --graph` cross-check. Off by default: proxy()'s capture argument
// receives a copy of every message the broker forwards, not just
// subscription frames, so this has a real cost while running.
//
// Instantiated only when [broker] subscription_table = true, so the
// zero-cost claim in ZMQ_DEVELOPMENT.md holds: with the setting off, this
// class -- and the capture socket it owns -- never exist.
class SubscriptionTable {
public:
  // Creates and binds the PUB capture socket. Must be called (and the
  // returned ref passed as proxy()'s `capture` argument) before the proxy
  // thread starts; start() may happen any time after.
  zmq::socket_ref bind(zmq::context_t &context,
                       std::string const &capture_endpoint) {
    _capture = zmq::socket_t(context, zmq::socket_type::pub);
    // Bounded on purpose (see proxy()'s comment above): this must never
    // block, so a slow/absent reader just loses the oldest notifications.
    _capture.set(zmq::sockopt::sndhwm, 1000);
    _capture.bind(capture_endpoint);
    return _capture;
  }

  // Starts the reader thread (decodes subscribe/unsubscribe notifications
  // off the capture endpoint into a topic -> subscriber-count table) and the
  // publisher thread (emits that table on the SUBSCRIPTIONS_TOPIC topic every
  // `publish_period`, through an ordinary PUB connected to the broker's own
  // frontend -- the same path any agent publishes through).
  void start(zmq::context_t &context, std::string const &capture_endpoint,
            std::string const &frontend_address,
            std::chrono::milliseconds publish_period) {
    _running = true;
    _reader_thread = thread([this, &context, capture_endpoint]() {
      zmq::socket_t reader(context, zmq::socket_type::sub);
      reader.set(zmq::sockopt::subscribe, "");
      reader.set(zmq::sockopt::rcvtimeo, 300);
      reader.connect(capture_endpoint);
      while (_running) {
        zmq::multipart_t msg;
        if (!msg.recv(reader)) continue;
        // A subscribe/unsubscribe notification is always exactly one frame:
        // a 0x01/0x00 flag byte followed by the topic. Every ordinary MADS
        // message the proxy also mirrors here has at least two frames
        // (topic + payload), so frame count alone tells them apart without
        // looking at payload content (the broker stays payload-opaque).
        if (msg.size() != 1) continue;
        const string part = msg.at(0).to_string();
        if (part.empty()) continue;
        const uint8_t flag = static_cast<uint8_t>(part[0]);
        const string topic = part.substr(1);
        std::lock_guard<std::mutex> lock(_mutex);
        if (flag == 1) {
          _counts[topic]++;
        } else if (flag == 0) {
          auto it = _counts.find(topic);
          if (it != _counts.end() && --it->second <= 0)
            _counts.erase(it);
        }
      }
      reader.close();
    });

    _publish_thread = thread([this, &context, frontend_address, publish_period]() {
      zmq::socket_t pub(context, zmq::socket_type::pub);
      pub.connect(frontend_address);
      while (_running) {
        std::this_thread::sleep_for(publish_period);
        if (!_running) break;
        nlohmann::json j = nlohmann::json::object();
        {
          std::lock_guard<std::mutex> lock(_mutex);
          for (auto const &[topic, count] : _counts)
            j[topic] = count;
        }
        zmq::multipart_t out;
        out.addstr(SUBSCRIPTIONS_TOPIC);
        out.addstr(Mads::detail::make_wire_header(
            WireFormat::Json, Mads::detail::Comp::None, false));
        out.addstr(Mads::detail::encode_payload(j, WireFormat::Json));
        out.send(pub);
      }
      pub.close();
    });
  }

  // Joins both threads. Must be called before the context is closed.
  void stop() {
    _running = false;
    if (_reader_thread.joinable()) _reader_thread.join();
    if (_publish_thread.joinable()) _publish_thread.join();
    try { _capture.close(); } catch (...) {}
  }

  ~SubscriptionTable() { stop(); }

private:
  std::atomic<bool> _running{false};
  std::thread _reader_thread, _publish_thread;
  std::mutex _mutex;
  std::map<std::string, int> _counts;
  zmq::socket_t _capture;
};

// Reports the one broker failure mode libzmq otherwise swallows entirely: an
// inbound agent connection that could not be accepted because the process has
// run out of file descriptors.
//
// libzmq's tcp_listener_t::accept() lists EMFILE and ENFILE among the errnos
// it treats as non-fatal, so it fires ZMQ_EVENT_ACCEPT_FAILED and returns --
// and with no monitor attached, the refused agent produces no output at all.
// The broker looks healthy while silently turning every new agent away. Worse,
// the listening socket stays readable, so libzmq retries the failing accept as
// fast as it can poll; that is why everything here is rate-limited.
//
// The monitors subscribe to ZMQ_EVENT_ACCEPT_FAILED *only*. On an XPUB/XSUB
// pair carrying hundreds of agents, ZMQ_EVENT_ALL would deliver a per-peer
// event storm for no benefit.
class AcceptWatch {
public:
  // Must be called before socket.bind(): SocketMonitor's ordering contract is
  // that libzmq may fire (and an unattached monitor miss) events raised while
  // the socket is coming up.
  void watch(zmq::socket_t &socket, string const &address) {
    auto entry = make_unique<Watched>();
    entry->address = address;
    entry->monitor.start(socket, ZMQ_EVENT_ACCEPT_FAILED);
    _watched.push_back(std::move(entry));
  }

  void start_reporting(uint64_t fd_soft_limit, bool daemon) {
    if (_watched.empty())
      return;
    _running = true;
    _thread = thread([this, fd_soft_limit, daemon]() {
      report_loop(fd_soft_limit, daemon);
    });
  }

  // Must run before the watched sockets are closed and before the context is
  // terminated: SocketMonitor::stop() is what releases each monitor's inproc
  // PAIR socket, and a leaked one makes zmq_ctx_term() block forever.
  void stop() {
    _running = false;
    if (_thread.joinable())
      _thread.join();
    for (auto &w : _watched)
      w->monitor.stop();
    _watched.clear();
  }

  ~AcceptWatch() { stop(); }

private:
  // SocketMonitor is non-copyable and non-movable, so the entries are held by
  // pointer to keep the vector itself assignable.
  struct Watched {
    Mads::SocketMonitor monitor;
    string address;
    /// Failures already attributed to this endpoint. Only used to spot which
    /// socket a new refusal came from, so the message names the one that just
    /// turned an agent away rather than whichever failed first.
    uint64_t seen = 0;
  };

  static constexpr auto SUMMARY_PERIOD = 10s;
  static constexpr auto POLL_PERIOD = 250ms;

  void report_loop(uint64_t fd_soft_limit, bool /*daemon*/) {
    uint64_t reported = 0;
    // Latched separately per failure class. A refused connection is not always
    // descriptor exhaustion -- ECONNABORTED, for a client that hangs up mid
    // handshake, is routine -- and one of those must not consume the one-shot
    // explanation that the descriptor-exhaustion case exists to deliver.
    bool explained_exhaustion = false;
    bool explained_other = false;
    // Kept across polls: a refusal seen while the rollup timer has not expired
    // still has to be attributable when the timer finally does.
    string address;
    int last_errno = 0;
    auto next_summary = chrono::steady_clock::now() + SUMMARY_PERIOD;

    while (_running) {
      this_thread::sleep_for(POLL_PERIOD);

      // The counters are monotonic, so summing them and remembering what has
      // already been reported is all the bookkeeping a rollup needs.
      uint64_t total = 0;
      for (auto &w : _watched) {
        const auto st = w->monitor.state();
        total += st.accept_failures;
        if (st.accept_failures > w->seen) {
          w->seen = st.accept_failures;
          address = w->address;
          last_errno = st.last_event_value;
        }
      }
      if (total <= reported)
        continue;

      const uint64_t fresh = total - reported;
      const bool exhausted = Mads::detail::is_fd_exhaustion(last_errno);
      bool &explained = exhausted ? explained_exhaustion : explained_other;

      if (!explained) {
        explained = true;
        reported = total;
        next_summary = chrono::steady_clock::now() + SUMMARY_PERIOD;
        if (exhausted) {
          dashboard.log(cerr) << fg::red << timestamp()
               << "OUT OF FILE DESCRIPTORS: refused an agent connection on "
               << address << "." << fg::reset << endl
               << fg::yellow
               << "  The open-file limit is " << fd_soft_limit
               << " and every connected agent needs "
               << Mads::detail::FD_PER_AGENT
               << " descriptors (publisher + subscriber), plus one more while "
                  "it fetches"
               << endl
               << "  its settings -- room for about "
               << Mads::detail::agent_capacity(fd_soft_limit)
               << " agents. Set `max_open_files` in the [broker] section of "
                  "the settings"
               << endl
               << "  file, or LimitNOFILE= in the systemd unit, to raise it."
               << fg::reset << endl;
        } else {
          dashboard.log(cerr) << fg::red << timestamp()
               << "Refused an inbound connection on " << address << ": "
               << std::strerror(last_errno) << fg::reset << endl;
        }
        continue;
      }

      // Already explained once. Roll the rest up rather than let a listener
      // that re-fires continuously scroll the explanation off the screen.
      if (chrono::steady_clock::now() >= next_summary) {
        dashboard.log(cerr) << fg::red << timestamp() << fresh
             << " more inbound connection(s) refused"
             << (exhausted ? " (out of file descriptors)" : "") << fg::reset
             << endl;
        reported = total;
        next_summary = chrono::steady_clock::now() + SUMMARY_PERIOD;
      }
    }
  }

  vector<unique_ptr<Watched>> _watched;
  thread _thread;
  std::atomic<bool> _running{false};
};

// Turns a libzmq failure into something an operator can act on when the cause
// is a full descriptor table.
//
// Without this the broker dies during startup with a bare
// "libc++abi: terminating due to uncaught exception of type zmq::error_t: Too
// many open files" -- the least explanatory failure in the whole system, and
// easy to reach now that `max_open_files` can lower the limit as well as raise
// it. Descriptor exhaustion while the broker is creating its *own* sockets is
// fatal (unlike a refused agent, which AcceptWatch merely reports), so this
// says what happened and what the limit would have to be.
string explain_zmq_error(zmq::error_t const &e, uint64_t fd_soft_limit) {
  string message = e.what();
  if (!Mads::detail::is_fd_exhaustion(e.num()))
    return message;
  return message + "\n  The broker ran out of file descriptors while setting "
                   "up its own sockets: the limit is " +
         std::to_string(fd_soft_limit) + ", and it needs about " +
         std::to_string(Mads::detail::FD_BROKER_OVERHEAD) +
         " for itself before a single agent connects.\n  Raise "
         "`max_open_files` in the [broker] section of the settings file, or "
         "LimitNOFILE= in the systemd unit.";
}

// Install SIGINT/SIGTERM handlers that request a clean shutdown by stopping
// the process-wide run flag. Used in daemon mode so a `kill`/`systemctl stop` (or CTRL-C)
// unwinds the proxy and stops advertising instead of killing the process
// abruptly. Only async-signal-safe work is done here (a store to an atomic).
void install_signal_handlers() {
  std::signal(SIGINT, [](int) { Mads::Runtime::stop_process(); });
  std::signal(SIGTERM, [](int) { Mads::Runtime::stop_process(); });
}

std::string &read_settings_file(std::string const &settings_path) {
  static std::string ini_table_content = "";
  std::ifstream t(settings_path);
  std::stringstream buffer;
  buffer << t.rdbuf();
  ini_table_content = buffer.str();
  return ini_table_content;
}

// Reads the editor public keys of the remote-edit service: the first line of
// every `*.pub` file in `dir`. Malformed files (not a 40 character Z85 key)
// are reported and skipped, so a stray file can never widen the allowlist.
std::set<std::string> load_editor_keys(filesystem::path const &dir) {
  std::set<std::string> keys;
  error_code ec;
  if (!filesystem::is_directory(dir, ec))
    return keys;
  for (auto const &entry : filesystem::directory_iterator(dir, ec)) {
    if (entry.path().extension() != ".pub")
      continue;
    ifstream f(entry.path());
    string line;
    getline(f, line);
    while (!line.empty() && isspace(static_cast<unsigned char>(line.back())))
      line.pop_back();
    if (line.size() != 40) {
      dashboard.log(cerr) << fg::yellow << "Ignoring editor key " << entry.path().string()
           << " (not a Z85 public key)" << fg::reset << endl;
      continue;
    }
    keys.insert(line);
  }
  return keys;
}

/*
  __  __       _
 |  \/  | __ _(_)_ __
 | |\/| |/ _` | | '_ \
 | |  | | (_| | | | | |
 |_|  |_|\__,_|_|_| |_|

*/

int main(int argc, char **argv) {
  bool running = true, reload = false;
  string settings_path = SETTINGS_PATH;
  filesystem::path prefix(Mads::exec_dir(".."));
  filesystem::path keys_dir = prefix / "etc";
  unique_ptr<Mads::CurveAuth> curve_auth_ptr = nullptr;
  Options options(argv[0]);
  string nic = "lo0";
  string key_name;
  bool crypto = false;
  bool daemon = false;
  vector<string> desc{"FRONTEND msg in   ", "FRONTEND bytes in ",
                      "FRONTEND msg out  ", "FRONTEND bytes out",
                      "BACKEND msg in    ", "BACKEND bytes in  ",
                      "BACKEND msg out   ", "BACKEND bytes out "};
  ServiceDiscovery discovery_service(MADS_SERVICE_PORT);
  ServiceDiscovery::ServiceInfo service_info;
  service_info.room = MADS_SERVICE_ROOM;
  service_info.encrypted = false;

  // clang-format off
  options.add_options()
    ("s,settings", "Settings file path", value<string>())
    ("d,daemon", "Run as daemon")
    ("crypto", "Enable CURVE encryption (requires proper setup)", value<string>()->implicit_value("broker"))
    ("keys_dir", "Directory containing CURVE keypairs",
      value<string>()->implicit_value(keys_dir.string()))
    ("r,room", "Service discovery room name", value<string>()->implicit_value(MADS_SERVICE_ROOM))
    ("v,version", "Print version")
    ("h,help", "Print usage");
  // clang-format on

  ParseResult options_parsed;
  try {
    options_parsed = options.parse(argc, argv);
  } catch (const cxxopts::exceptions::exception &e) {
    dashboard.log(cerr) << fg::red << "Error parsing command line: " << e.what() 
         << style::reset << endl;
    std::exit(EXIT_FAILURE);
  }

  if (options_parsed.unmatched().size() > 0) {
    dashboard.log(cerr) << fg::red << "Unrecognized command line options: ";
    for (const auto &opt : options_parsed.unmatched()) {
      dashboard.log(cerr) << opt << " ";
    }
    dashboard.log(cerr) << fg::reset << endl;
    std::exit(EXIT_FAILURE);
  }

  if (options_parsed.count("help")) {
    dashboard.log(cout) << argv[0] << " ver. " << Mads::version() << endl;
    dashboard.log(cout) << options.help() << endl;
    return 0;
  }
  if (options_parsed.count("version")) {
    dashboard.log(cout) << Mads::version() << endl;
    return 0;
  }
  if (options_parsed.count("daemon")) {
    daemon = true;
  }
  // The interactive loop polls stdin for key presses: without a terminal
  // (launchd/systemd, nohup, `< /dev/null`) select() reports EOF as readable
  // at once and the loop spins at 100% CPU. Behave as if -d was given.
#ifdef _WIN32
  if (!daemon && !_isatty(_fileno(stdin))) {
#else
  if (!daemon && !isatty(STDIN_FILENO)) {
#endif
    daemon = true;
    dashboard.log(cout) << fg::yellow
         << "stdin is not a terminal, running as daemon (as with -d)"
         << fg::reset << endl;
  }
  if (options_parsed.count("settings") != 0) {
    settings_path = options_parsed["settings"].as<string>();
  } else {
    struct stat buf;
    if (stat(settings_path.c_str(), &buf) != 0)
      settings_path = Mads::exec_dir("../etc/" SETTINGS_PATH);
  }
  if (options_parsed.count("room") != 0) {
    service_info.room = options_parsed["room"].as<string>();
  }

  filesystem::path executable(argv[0]);
  string name = executable.stem().string();
  name = name.substr(name.find_last_of("-") + 1);
  dashboard.log(cout) << style::italic << "Reading settings from " << style::bold
       << settings_path << " [" << name << "]" << style::reset << endl;
  dashboard.header(LIB_VERSION, service_info.room);
  dashboard.endpoint("Settings file", settings_path);
  dashboard.endpoint("Security", "off (plain tcp)");

  // Configurations
  toml::table config;

  try {
    config = toml::parse_file(settings_path);
    static_cast<void>(config);
  } catch (const toml::parse_error &err) {
    dashboard.log(cout) << fg::red << "Cannot open settings file " << settings_path << ", "
         << err << style::reset << endl;
    std::exit(EXIT_FAILURE);
  }

  if (options_parsed.count("crypto") != 0) {
    key_name = options_parsed["crypto"].as<string>();
    if (options_parsed.count("keys_dir") != 0) {
      keys_dir = filesystem::path(options_parsed["keys_dir"].as<string>());
    }
    dashboard.log(cout) << fg::cyan << "Enabling CURVE encryption for broker sockets" << endl
         << "  Searching for keys in " << style::bold << keys_dir.string()
         << style::reset << endl
         << fg::cyan << "  Broker key name: " << style::bold << key_name
         << "[.key|.pub]" << fg::reset << endl;
    crypto = true;
    service_info.encrypted = true;
    dashboard.endpoint("Security", "CURVE, broker key '" + key_name + "'");
  }

  unsigned int timecode_fps =
      config["agents"]["timecode_fps"].value_or(MADS_FPS);

  string frontend_address, backend_address, settings_address;
  frontend_address = config[name]["frontend_address"].value_or(BROKER_FRONTEND);
  backend_address = config[name]["backend_address"].value_or(BROKER_BACKEND);
  settings_address = config[name]["settings_address"].value_or(BROKER_SETTINGS);

  // Service discovery advertises tcp ports only: an ipc:// endpoint means
  // nothing to the remote hosts discovery exists for (local agents learn it
  // from the `transport` settings command instead).
  for (auto const &[role, address] :
       {pair<string, string>{"frontend", frontend_address},
        {"backend", backend_address},
        {"settings", settings_address}}) {
    auto ep = Mads::detail::parse_endpoint(address);
    if (ep && ep->port_number())
      service_info.ports[role] = *ep->port_number();
    else
      dashboard.log(cerr) << fg::yellow << "Not advertising the " << role << " address "
           << address << " (not a tcp address with a numeric port)"
           << fg::reset << endl;
  }
  service_info.prefer_loopback_for_local_services =
      config[name]["prefer_loopback_for_local_services"].value_or(true);

  // ZMQ_DEVELOPMENT.md §1.2: one I/O thread is the libzmq default, so an
  // unedited mads.ini creates the context exactly as before. A bad value in
  // the ini file should not stop the broker from starting, so clamp rather
  // than throw.
  int io_threads = config[name]["io_threads"].value_or(1);
  if (io_threads < 1) {
    dashboard.log(cerr) << fg::yellow << "Invalid [broker] io_threads = " << io_threads
         << ", clamping to 1" << fg::reset << endl;
    io_threads = 1;
  }
  auto socket_options =
      Mads::detail::SocketOptions::resolve(config["agents"], config[name]);

  // The descriptor budget, settled before a single socket is bound so that the
  // figure reported below is the one the proxy actually runs under.
  //
  // Fleet size is bounded by this limit, not by anything in libzmq: every
  // connected agent holds two of the broker's descriptors for as long as it
  // stays connected (its publisher on the XSUB frontend, its subscriber on the
  // XPUB backend) and a third while it fetches its settings. A stock Linux
  // soft limit of 1024 therefore walls a fleet in at roughly 490 agents -- and
  // libzmq refuses everything past that almost silently, which is what
  // AcceptWatch above exists to report.
  // Read from the broker's own section only, like io_threads and
  // settings_workers: this is a property of the broker process, not a
  // socket option an agent could meaningfully inherit from [agents].
  const auto requested_fd_limit =
      config[name]["max_open_files"].value<int64_t>();
  const auto fd_plan = Mads::detail::plan_fd_limit(
      requested_fd_limit, Mads::detail::query_fd_limits());
  const auto fd_outcome = Mads::detail::apply_fd_limit(fd_plan);
  if (!fd_plan.message.empty()) {
    if (fd_plan.warn)
      dashboard.log(cerr) << fg::yellow << fd_plan.message << fg::reset << endl;
    else
      dashboard.log(cout) << fd_plan.message << endl;
  }
  if (!fd_outcome.error.empty()) {
    dashboard.log(cerr) << fg::red << "Could not set the open-file limit: "
         << fd_outcome.error << fg::reset << endl;
  }
  const uint64_t fd_soft_limit = fd_outcome.limits.soft;
  dashboard.endpoint("Runtime", "io_threads " + to_string(io_threads) +
                                    ", open files " + to_string(fd_soft_limit));

  // ZMQ_DEVELOPMENT.md §2.2: off by default. See SubscriptionTable's comment
  // above for the cost this opts into.
  const bool subscription_table_enabled =
      config[name]["subscription_table"].value_or(false);

  // Create broker sockets
  zmq::context_t context(io_threads);
  zmq::socket_t frontend(context, zmq::socket_type::xsub);
  zmq::socket_t backend(context, zmq::socket_type::xpub);
  socket_options.apply(frontend);
  socket_options.apply(backend);
  if (subscription_table_enabled) {
    // VERBOSER, not just VERBOSE: VERBOSE only forwards every individual
    // *subscribe*, still collapsing unsubscribes down to the topic's final
    // 1->0 transition. That would silently under-decrement the refcount
    // whenever one of several subscribers to the same topic leaves while
    // others remain. VERBOSER forwards every individual subscribe AND
    // unsubscribe, which is what per-subscriber accounting needs.
    backend.set(zmq::sockopt::xpub_verboser, true);
  }
  if (crypto) {
    auto whitelist = config[name]["ip_whitelist"].as_array();
    bool verbose = config[name]["auth_verbose"].value_or(false);
    curve_auth_ptr = make_unique<Mads::CurveAuth>(context);
    if (whitelist) {
      whitelist->for_each([&](const toml::node &n) {
        if (toml::is_string<decltype(n)>) {
          curve_auth_ptr->allowed_ips.push_back(n.as_string()->get());
        }
      });
    }
    curve_auth_ptr->setup_auth(verbose ? Mads::auth_verbose::on
                                       : Mads::auth_verbose::off);
    try {
      curve_auth_ptr->fetch_public_keys(keys_dir);
    } catch (const runtime_error &e) {
      dashboard.log(cerr) << fg::red << "Error setting up CURVE authentication: " << e.what()
           << fg::reset << endl;
      curve_auth_ptr = nullptr;
      frontend.close();
      backend.close();
      context.close();
      std::exit(EXIT_FAILURE);
    }
    try {
      curve_auth_ptr->setup_curve_server(frontend, key_name);
      curve_auth_ptr->setup_curve_server(backend, key_name);
    } catch (const runtime_error &e) {
      dashboard.log(cerr) << fg::red << e.what() << fg::reset << endl;
      curve_auth_ptr = nullptr;
      frontend.close();
      backend.close();
      context.close();
      std::exit(EXIT_FAILURE);
    }
  }

  // Local transport (detail/transport.hpp, detail/broker_ipc.hpp): each
  // socket is bound a second time on an ipc:// endpoint, so agents on this
  // host can skip the loopback tcp stack. An ipc problem only costs the ipc
  // endpoint (which is then not offered to agents); tcp service is unaffected.
  // The CURVE server setup and socket options above are per socket, so they
  // apply to the ipc endpoints too.
  Mads::detail::BrokerIpcConfig ipc = Mads::detail::resolve_broker_ipc(
      config[name], frontend_address, backend_address, settings_address);
  Mads::detail::IpcSocketFile frontend_ipc_file, backend_ipc_file,
      settings_ipc_file;
  // Kernel buffers for the ipc endpoints only (ipc_sndbuf/ipc_rcvbuf).
  const auto ipc_buffers =
      Mads::detail::IpcBuffers::resolve(config["agents"], config[name]);
  // Called on every orderly exit path: libzmq does not remove the socket
  // files on close (see detail/broker_ipc.hpp). A crash leaves stale files,
  // which the next broker's bind() replaces.
  auto remove_ipc_files = [&]() {
    frontend_ipc_file.remove();
    backend_ipc_file.remove();
    settings_ipc_file.remove();
  };
  auto report_ipc_warnings = [&]() {
    for (auto const &w : ipc.warnings)
      dashboard.log(cerr) << fg::yellow << "ipc: " << w << fg::reset << endl;
    ipc.warnings.clear();
  };
  report_ipc_warnings();
  // A socket has a single monitor, which sees the accept failures of every
  // endpoint bound on it, so each AcceptWatch label names both endpoints.
  auto watch_label = [](string const &tcp, string const &ipc_endpoint) {
    return ipc_endpoint.empty() ? tcp : tcp + " / " + ipc_endpoint;
  };

  // Attached before the binds below, per SocketMonitor's ordering contract.
  AcceptWatch accept_watch;

  try {
    dashboard.log(cout) << "Binding broker frontend (XSUB) at " << style::bold
              << frontend_address << style::reset << endl;
    accept_watch.watch(frontend, watch_label(frontend_address, ipc.frontend));
    frontend.bind(frontend_address);
    if (Mads::detail::bind_broker_ipc(frontend, ipc.frontend,
                                      frontend_ipc_file, ipc.warnings,
                                      ipc_buffers))
      dashboard.log(cout) << "Binding broker frontend (XSUB) at " << style::bold
                << ipc.frontend << style::reset << endl;
    dashboard.log(cout) << "Binding broker backend (XPUB) at " << style::bold
              << backend_address << style::reset << endl;
    accept_watch.watch(backend, watch_label(backend_address, ipc.backend));
    backend.bind(backend_address);
    if (Mads::detail::bind_broker_ipc(backend, ipc.backend, backend_ipc_file,
                                      ipc.warnings, ipc_buffers))
      dashboard.log(cout) << "Binding broker backend (XPUB) at " << style::bold
                << ipc.backend << style::reset << endl;
    report_ipc_warnings();
    dashboard.endpoint("Frontend (XSUB)", frontend_address +
                                              (ipc.frontend.empty() ? "" : "  " + ipc.frontend));
    dashboard.endpoint("Backend (XPUB)", backend_address +
                                             (ipc.backend.empty() ? "" : "  " + ipc.backend));
  } catch (const zmq::error_t &e) {
    dashboard.log(cerr) << fg::red << "ZMQ error, could not bind broker sockets: "
         << explain_zmq_error(e, fd_soft_limit) << fg::reset << endl;
    remove_ipc_files();
    std::exit(EXIT_FAILURE);
  }

  // ZMQ_DEVELOPMENT.md §2.2: bound (not just constructed) before the proxy
  // thread starts below, so its socket_ref is ready wherever `proxy()` is
  // invoked. subscription_table itself stays unconstructed -- no capture
  // socket exists at all -- when the setting is off.
  unique_ptr<SubscriptionTable> subscription_table;
  zmq::socket_ref capture_ref;
  if (subscription_table_enabled) {
    // frontend_address is a bind address (e.g. "tcp://*:9090"), not
    // connectable, so the table's publisher needs an endpoint of its own to
    // join the frontend on. That used to be loopback TCP on the same port,
    // which silently published nothing whenever --crypto was on: with CURVE
    // the frontend is a CURVE *server*, and this publisher carries no client
    // keys, so libzmq dropped it during the ZMTP handshake -- before a
    // single frame was exchanged and without any error the broker could
    // report. A second, inproc bind fixes that for good: libzmq wires inproc
    // peers together as a direct pipe pair (socket_base_t::connect() creates
    // them with no engine and therefore no security mechanism), so this path
    // behaves identically with and without encryption, and skips a pointless
    // encrypt/decrypt round through the loopback interface either way.
    const string frontend_inproc = "inproc://mads-broker-frontend";
    frontend.bind(frontend_inproc);
    subscription_table = make_unique<SubscriptionTable>();
    capture_ref = subscription_table->bind(context, "inproc://mads-broker-capture");
    subscription_table->start(context, "inproc://mads-broker-capture",
                              frontend_inproc, 1000ms);
  }

  // ZMQ_DEVELOPMENT.md §3.6: ROUTER (external, CURVE-secured) <-proxy-> DEALER
  // (inproc) <- N worker REP sockets, replacing the single lockstep REP. The
  // handler reads plugin attachments off disk inside the loop, so one agent
  // fetching a large attachment used to block every other agent's settings
  // request behind it on the single REP; a worker pool removes that
  // head-of-line blocking. REQ<->ROUTER is a standard pairing and DEALER<->REP
  // preserves the envelope transparently, so unmigrated REQ agents are
  // unaffected -- the wire is identical to before.
  //
  // CURVE goes on the ROUTER only: the DEALER/REP hop is inproc, with no
  // handshake to secure.
  int settings_workers = config[name]["settings_workers"].value_or(2);
  if (settings_workers < 1) {
    dashboard.log(cerr) << fg::yellow << "Invalid [broker] settings_workers = "
         << settings_workers << ", clamping to 1" << fg::reset << endl;
    settings_workers = 1;
  }
  const string settings_workers_endpoint = "inproc://mads-broker-settings-workers";

  zmq::socket_t settings_router(context, zmq::socket_type::router);
  if (crypto)
    curve_auth_ptr->setup_curve_server(settings_router, key_name);
  socket_options.apply(settings_router);
  accept_watch.watch(settings_router,
                     watch_label(settings_address, ipc.settings));
  settings_router.bind(settings_address);
  const bool settings_ipc_bound = Mads::detail::bind_broker_ipc(
      settings_router, ipc.settings, settings_ipc_file, ipc.warnings,
      ipc_buffers);
  accept_watch.start_reporting(fd_soft_limit, daemon);
  dashboard.log(cout) << "Binding broker shared settings (ROUTER, " << settings_workers
       << " worker" << (settings_workers == 1 ? "" : "s") << ") at "
       << style::bold << settings_address << style::reset << endl;
  if (settings_ipc_bound)
    dashboard.log(cout) << "Binding broker shared settings (ROUTER) at " << style::bold
         << ipc.settings << style::reset << endl;
  report_ipc_warnings();
  dashboard.endpoint("Settings (ROUTER)",
                     settings_address +
                         (settings_ipc_bound ? "  " + ipc.settings : "") + "  (" +
                         to_string(settings_workers) + " worker" +
                         (settings_workers == 1 ? "" : "s") + ")");

  // Reply to the `transport` command, fixed once the binds above are done:
  // an endpoint that failed to bind has been cleared, so it is not offered.
  const string transport_reply = Mads::detail::transport_reply(ipc, crypto);

  // Default-constructed and assigned inside the try below rather than
  // constructed in place: creating a socket allocates its mailbox, which is
  // where a too-low descriptor limit kills the broker, and the handler must
  // be able to explain that instead of letting the exception reach
  // std::terminate. The sockets have to outlive the try, hence the split.
  zmq::socket_t settings_dealer;
  zmq::socket_t settings_proxy_controlled;
  zmq::socket_t settings_proxy_controller;
  try {
    settings_dealer = zmq::socket_t(context, zmq::socket_type::dealer);
    settings_dealer.bind(settings_workers_endpoint);

    // Steerable so shutdown can TERMINATE it deterministically, exactly like
    // the frontend/backend proxy() above.
    settings_proxy_controlled = zmq::socket_t(context, zmq::socket_type::rep);
    settings_proxy_controlled.bind("inproc://mads-broker-settings-proxy-ctrl");
    settings_proxy_controller = zmq::socket_t(context, zmq::socket_type::req);
    settings_proxy_controller.connect(
        "inproc://mads-broker-settings-proxy-ctrl");
  } catch (const zmq::error_t &e) {
    dashboard.log(cerr) << fg::red << "ZMQ error, could not create broker settings sockets: "
         << explain_zmq_error(e, fd_soft_limit) << fg::reset << endl;
    std::exit(EXIT_FAILURE);
  }
  thread settings_proxy_thread(proxy, ref(settings_router), ref(settings_dealer),
                               ref(settings_proxy_controlled), zmq::socket_ref());

  // Remote settings editing (src/ini/remote_edit.hpp), opt-in. The ipc
  // listener is plaintext and guarded by the owner-only ipc directory; the
  // tcp one only exists with --crypto, is a CURVE server with the broker's
  // own keypair, and admits ONLY the editor keys of editors_dir (a separate
  // ZAP domain: a bus key cannot edit). Any doubt means no listener.
  namespace Remote = Mads::Ini::Remote;
  unique_ptr<Remote::EditService> edit_service;
  vector<Remote::Listener> edit_listeners;
  std::atomic<bool> edit_running{false};
  thread edit_thread;
  if (config[name]["remote_edit"].value_or(false)) {
    const string edit_address =
        config[name]["edit_address"].value_or("tcp://*:9094"s);
    auto edit_ep = Mads::detail::parse_endpoint(edit_address);
    int edit_port = 0;
    if (edit_ep && edit_ep->is_tcp() && edit_ep->port_number())
      edit_port = *edit_ep->port_number();
    else
      dashboard.log(cerr) << fg::yellow << "remote_edit: edit_address " << edit_address
           << " is not a tcp address with a numeric port; no tcp listener"
           << fg::reset << endl;

    // ipc: same on/off switch as the bus sockets' ipc.
    if (config[name]["ipc"].value_or(Mads::detail::BROKER_IPC_DEFAULT) &&
        Mads::detail::zmq_has_ipc()) {
      string edit_ipc = config[name]["edit_ipc"].value_or(""s);
      try {
        if (!edit_ipc.empty()) {
          auto e = Mads::detail::parse_endpoint(edit_ipc);
          if (!e || !e->is_ipc()) {
            dashboard.log(cerr) << fg::yellow << "remote_edit: edit_ipc = \"" << edit_ipc
                 << "\" is not an ipc:// endpoint; ignored" << fg::reset
                 << endl;
            edit_ipc.clear();
          }
        } else if (edit_port > 0) {
          edit_ipc = Remote::local_endpoint(
              edit_port, filesystem::path(config[name]["ipc_dir"].value_or(""s)));
        }
      } catch (const exception &e) {
        dashboard.log(cerr) << fg::yellow << "remote_edit: no ipc endpoint: " << e.what()
             << fg::reset << endl;
        edit_ipc.clear();
      }
      if (!edit_ipc.empty()) {
        edit_listeners.push_back({edit_ipc, std::nullopt});
        dashboard.endpoint("Editing (ipc)", edit_ipc + "  (this host only)");
        dashboard.log(cout) << "Settings editing on " << style::bold << edit_ipc
             << style::reset << style::italic << " (ipc, this host only)"
             << style::reset << endl;
      }
    }

    // tcp: CURVE and/or the editing password (see remote_edit.hpp for the
    // access-control table). A password file that exists but cannot be used
    // counts as "no password": the tcp listener is never weakened by it.
    optional<Remote::PasswordVerifier> verifier;
    if (edit_port > 0) {
      filesystem::path password_file =
          config[name]["edit_password_file"].value<string>()
              ? filesystem::path(*config[name]["edit_password_file"].value<string>())
              : Remote::password_file_for(settings_path);
      try {
        vector<string> password_warnings;
        verifier = Remote::read_password_file(password_file, &password_warnings);
        for (auto const &w : password_warnings)
          dashboard.log(cerr) << fg::yellow << "remote_edit: " << w << fg::reset << endl;
      } catch (const exception &e) {
        dashboard.log(cerr) << fg::red << "remote_edit: unusable password file "
             << password_file.string() << ": " << e.what()
             << " -- treating it as no password" << fg::reset << endl;
      }
    }
    if (edit_port > 0) {
      const bool password = verifier.has_value();
      if (!crypto && !password) {
        dashboard.log(cerr) << fg::yellow
             << "remote_edit over tcp needs --crypto or an editing password "
                "(mads ini --set-password): serving the ipc endpoint only"
             << fg::reset << endl;
      } else if (!crypto) {
        // Development mode: no CURVE, the password alone gates the listener.
        edit_listeners.push_back({edit_address, std::nullopt, true});
        dashboard.endpoint("Editing (tcp)",
                           edit_address + "  (password, NOT encrypted)");
        service_info.ports[Remote::kDiscoveryPortName] = edit_port;
        dashboard.log(cerr) << fg::yellow << "Settings editing on " << style::bold
             << edit_address << style::reset << fg::yellow
             << " (password, NOT encrypted: development/trusted networks only)"
             << fg::reset << endl;
      } else {
        try {
          filesystem::path editors_dir =
              config[name]["editors_dir"].value<string>()
                  ? filesystem::path(*config[name]["editors_dir"].value<string>())
                  : keys_dir / "editors";
          // The folder holds public keys only, so it is world-readable.
          error_code ec;
          if (!filesystem::exists(editors_dir, ec)) {
            if (filesystem::create_directories(editors_dir, ec)) {
#ifndef _WIN32
              filesystem::permissions(
                  editors_dir,
                  filesystem::perms::owner_all | filesystem::perms::group_read |
                      filesystem::perms::group_exec |
                      filesystem::perms::others_read |
                      filesystem::perms::others_exec,
                  filesystem::perm_options::replace, ec);
#endif
              dashboard.log(cout) << fg::yellow << "Created the editors folder "
                   << editors_dir.string()
                   << ": copy editor public keys (*.pub) there and restart the broker"
                   << fg::reset << endl;
            } else if (ec) {
              dashboard.log(cerr) << fg::yellow << "Cannot create the editors folder "
                   << editors_dir.string() << ": " << ec.message()
                   << fg::reset << endl;
            }
          }
          auto allowed = load_editor_keys(editors_dir);
          const char *kind = "editor";
          if (allowed.empty() && password) {
            // The password is the second factor: bus keys may then connect.
            allowed = curve_auth_ptr->client_public_keys();
            kind = "bus";
          }
          if (allowed.empty()) {
            dashboard.log(cerr) << fg::yellow << "remote_edit: no editor keys (*.pub) in "
                 << editors_dir.string() << "; no tcp listener" << fg::reset
                 << endl;
          } else {
            auto kp = curve_auth_ptr->load_server_keypair(key_name);
            // Before binding: the domain exists in the ZAP handler first.
            curve_auth_ptr->configure_domain_curve(Remote::kZapDomain, allowed);
            edit_listeners.push_back(
                {edit_address, Remote::ServerKeys{kp.public_key, kp.secret_key},
                 password});
            service_info.ports[Remote::kDiscoveryPortName] = edit_port;
            dashboard.endpoint("Editing (tcp)",
                               edit_address + "  (CURVE, " +
                                   to_string(allowed.size()) + " " + kind +
                                   " key" + (allowed.size() == 1 ? "" : "s") +
                                   (password ? ", password" : "") + ")");
            dashboard.log(cout) << "Settings editing on " << style::bold << edit_address
                 << style::reset << style::italic << " (CURVE, "
                 << allowed.size() << " " << kind << " key"
                 << (allowed.size() == 1 ? "" : "s")
                 << (password ? ", password" : "") << ")" << style::reset
                 << endl;
          }
        } catch (const exception &e) {
          dashboard.log(cerr) << fg::yellow << "remote_edit: no tcp listener: " << e.what()
               << fg::reset << endl;
        }
      }
    }

    if (edit_listeners.empty()) {
      dashboard.log(cerr) << fg::yellow << "remote_edit is on but no endpoint is available"
           << fg::reset << endl;
    } else {
      edit_service = make_unique<Remote::EditService>(
          settings_path,
          static_cast<size_t>(
              std::max<int64_t>(0, config[name]["edit_backups"].value_or(10))),
          verifier);
      edit_service->log = [&](string const &line) {
        dashboard.log(cout) << fg::yellow << timestamp()
             << "Settings editing: " << line << fg::reset << endl;
      };
    }
  }
  // Joins the service thread (which removes its ipc socket file on return).
  // Called on every exit path, before the context is closed.
  auto stop_edit_service = [&]() {
    edit_running = false;
    if (edit_thread.joinable())
      edit_thread.join();
  };

  string ini_table = read_settings_file(settings_path);
  // The parsed settings the workers look attachments up in. Replaced as a
  // whole under ini_table_mutex by the watcher, so a worker always sees one
  // consistent version (and keeps it alive through its shared_ptr copy).
  shared_ptr<const toml::table> attachment_config =
      make_shared<const toml::table>(config);
  std::mutex ini_table_mutex;

  // Each worker's REP loop body is the pre-ROUTER handler verbatim: same
  // commands, same frame layout, same check_version() handling.
  auto settings_worker_body = [&]() {
    // Everything below runs on its own thread, so an escaping zmq::error_t
    // would reach std::terminate rather than any handler in main(). Creating
    // this socket is the broker's last descriptor allocation during startup
    // and so the first thing a too-low limit kills; see the catch at the end.
    try {
    zmq::socket_t settings(context, zmq::socket_type::rep);
    settings.set(zmq::sockopt::rcvtimeo, 1000);
    settings.connect(settings_workers_endpoint);
    while (running) {
      zmq::multipart_t msg;
      zmq::multipart_t content;
      content.addstr(Mads::version());
      if (msg.recv(settings)) {
        if (msg.size() < 2) {
          dashboard.log(cerr) << fg::red << timestamp()
               << "Received malformed message from agent, "
               << "expected at least 2 parts" << fg::reset << endl;
          continue;
        }
        string agent_version = msg.at(0).to_string();
        string cmd = msg.at(1).to_string();
        string agent_name = "unknown";
        if (msg.size() == 3) {
          agent_name = msg.at(2).to_string();
        }
        if (cmd == "settings") {
          if (!Mads::check_version(agent_version)) {
            dashboard.log(cerr) << fg::red << timestamp()
                 << "Received settings request from agent with wrong version: "
                 << agent_version << " (vs. " << Mads::version() << ")" << fg::reset
                 << endl;
          } else {
            dashboard.log(cout) << timestamp()
                 << "Sending settings to agent " << agent_name << " ("
                 << agent_version << ")" << endl;
            shared_ptr<const toml::table> current_config;
            {
              std::lock_guard<std::mutex> lock(ini_table_mutex);
              content.addstr(ini_table);
              current_config = attachment_config;
            }
            string attachment_path =
                (*current_config)[agent_name]["attachment"].value_or("");
            if (!attachment_path.empty()) {
              if (filesystem::path(attachment_path).is_relative()) {
                attachment_path = Mads::exec_dir(attachment_path);
              }
              if (!filesystem::exists(attachment_path)) {
                dashboard.log(cerr) << fg::red << timestamp()
                     << "Attachment path does not exist: " << attachment_path
                     << fg::reset << endl;
              } else {
                ifstream attachment_file(attachment_path,
                                         ios::in | ios::binary);
                stringstream attachment_content;
                dashboard.log(cout) << fg::yellow << timestamp()
                     << "  Attaching binary object: " << style::bold
                     << attachment_path << " ("
                     << filesystem::file_size(attachment_path) << " bytes)"
                     << fg::reset << style::reset << endl;
                attachment_content << attachment_file.rdbuf();
                content.addstr(attachment_content.str());
              }
            }
          }
          content.send(settings);
        } else if (cmd == "timecode") {
          chrono::system_clock::time_point now = chrono::system_clock::now();
          const string tc = to_string(Mads::timecode(now, timecode_fps));
          settings.send(zmq::buffer(tc), zmq::send_flags::none);
        } else if (cmd == "clock") {
          // Reply to Agent::measure_clock_offset()'s four-timestamp
          // exchange (src/clock_offset.hpp): t2 as the branch's very first
          // statement, t3 right before send, so the responder-side
          // processing time (t3-t2) the client subtracts out is as tight as
          // possible. Purely additive and stateless -- the broker never
          // tracks per-agent clock state; consensus among agents sharing a
          // clock domain lives on the bus (Mads::ClockConsensus), not here.
          // No version check, matching "timecode" above: an agent talking
          // to an old broker that doesn't know "clock" falls into the
          // generic branch below and gets back a bare [Mads::version()] reply,
          // which Agent::measure_clock_offset() detects (< 3 frames) and
          // degrades from gracefully.
          const int64_t t2 = Mads::epoch_us(chrono::system_clock::now());
          const int64_t t3 = Mads::epoch_us(chrono::system_clock::now());
          content.addstr(to_string(t2));
          content.addstr(to_string(t3));
          content.send(settings);
        } else if (cmd == Mads::detail::TRANSPORT_CMD) {
          // One frame of JSON (detail/transport.hpp). A broker predating
          // this command falls into the branch below instead and replies a
          // bare [Mads::version()], which agents read as "no ipc offered".
          settings.send(zmq::buffer(transport_reply), zmq::send_flags::none);
        } else {
          dashboard.log(cerr) << fg::yellow << timestamp()
               << "Got unexpected command " << cmd << fg::reset << endl;
          content.send(settings);
        }
      }
    }
    settings.close();
    } catch (const zmq::error_t &e) {
      // Composed into one string and written with a single << : every worker
      // hits this at the same moment, and separate << calls from each thread
      // interleave into an unreadable braid of half-messages.
      const string report = timestamp() + "Settings worker stopped: " +
                            explain_zmq_error(e, fd_soft_limit);
      dashboard.log(cerr) << fg::red << report << fg::reset << endl;
      // A worker that cannot open its socket leaves agents unable to fetch
      // settings at all, so this is a startup failure, not a degraded mode.
      Mads::Runtime::stop_process();
    }
  };

  vector<thread> settings_worker_threads;
  settings_worker_threads.reserve(settings_workers);
  for (int i = 0; i < settings_workers; ++i) {
    settings_worker_threads.emplace_back(settings_worker_body);
  }

  dashboard.log(cout) << "Timecode FPS: " << style::bold << timecode_fps << style::reset
       << endl;
  dashboard.endpoint("Timecode", to_string(timecode_fps) + " fps");

  // In daemon mode, install the shutdown signal handlers before the (possibly
  // slow) discovery startup so that a SIGINT/SIGTERM arriving during early
  // startup is handled gracefully rather than terminating the process.
  if (daemon) {
    install_signal_handlers();
  }

  auto discovery_interval = std::chrono::milliseconds(
      config[name]["discovery_interval_ms"].value_or(1000));

  // Attempt to start advertising once. Returns true on success. On failure
  // (e.g. the network is not up yet) it returns false and, unless quiet, prints
  // a warning. start_advertising() throws when there are no broadcast-capable
  // interfaces, which is exactly the situation we want to keep retrying from.
  dashboard.endpoint("Discovery", "disabled");
  auto try_start_discovery = [&](bool quiet) -> bool {
    try {
      discovery_service.start_advertising(service_info, discovery_interval);
      dashboard.endpoint("Discovery", "UDP port " + to_string(MADS_SERVICE_PORT) +
                                          ", room '" + service_info.room + "'");
      dashboard.log(cout) << "Advertising service on UDP discovery port " << MADS_SERVICE_PORT
           << " with room name '" << style::bold << service_info.room
           << style::reset << "'" << endl;
      return true;
    } catch (const runtime_error &e) {
      if (!quiet) {
        dashboard.log(cerr) << fg::red << "Error starting service discovery: " << e.what()
             << endl;
      }
      return false;
    }
  };

  // Background retry: when started as a daemon (e.g. as a system service during
  // early boot) the network may not be up yet. Keep trying to open the
  // advertising sockets every 5 seconds until it succeeds, so that advertising
  // eventually starts on its own. Interactively we just warn once.
  thread discovery_retry_thread;
  constexpr auto discovery_retry_interval = std::chrono::seconds(5);
  if (!try_start_discovery(false)) {
    if (daemon) {
      dashboard.log(cerr) << style::bold << "Will keep retrying every "
           << discovery_retry_interval.count() << "s in the background"
           << style::reset << fg::reset << endl;
      discovery_retry_thread = thread([&, discovery_retry_interval]() {
        while (Mads::Runtime::process_running() && !discovery_service.is_advertising()) {
          // Interruptible sleep so shutdown is not delayed by up to 5s.
          for (auto waited = std::chrono::milliseconds::zero();
               waited < discovery_retry_interval && Mads::Runtime::process_running();
               waited += std::chrono::milliseconds(100)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
          if (!Mads::Runtime::process_running()) {
            break;
          }
          if (try_start_discovery(true)) {
            break;
          }
        }
      });
    } else {
      dashboard.log(cerr) << style::bold << "Service discovery will be disabled" << style::reset
           << fg::reset << endl;
    }
  }

  // print settings URI for clients (interactive mode shows them in the footer)
  if (!daemon) {
  } else if (auto ep = Mads::detail::parse_endpoint(settings_address);
      ep && ep->port_number()) {
    dashboard.log(cout) << "Settings are provided on " << style::bold
         << "tcp://127.0.0.1:" << ep->port << style::reset << style::italic
         << " (loopback)" << style::reset << endl;
  } else {
    dashboard.log(cout) << "Settings are provided on " << style::bold << settings_address
         << style::reset << endl;
  }
  if (daemon && !ipc.settings.empty()) {
    dashboard.log(cout) << "Settings are provided on " << style::bold << ipc.settings
         << style::reset << style::italic << " (ipc, this host only)"
         << style::reset << endl;
  }

  if (edit_service) {
    edit_running = true;
    edit_thread = thread([&]() {
      try {
        Remote::serve(context, edit_listeners, *edit_service, edit_running);
      } catch (const exception &e) {
        // Never fatal: the broker carries on without the editing service.
        dashboard.log(cerr) << fg::red << timestamp()
             << "Settings editing unavailable: " << e.what() << fg::reset
             << endl;
      }
    });
  }

  Mads::Watcher settings_watcher(settings_path, 1s);
  thread settings_watcher_thread([&]() {
    string ini_tmp = "";
    settings_watcher.watch([&](const std::string &file_name) {
      // One Log for the whole report, so the footer is redrawn once.
      auto report = dashboard.log(cout);
      report << fg::yellow << timestamp() << "Reloading settings "
             << file_name << "... ";
      ini_tmp = read_settings_file(settings_path);
      try {
        auto parsed = make_shared<const toml::table>(toml::parse(ini_tmp));
        {
          std::lock_guard<std::mutex> lock(ini_table_mutex);
          ini_table = ini_tmp;
          attachment_config = std::move(parsed);
        }
        report << " done." << fg::reset << endl;
      } catch (const exception &e) {
        report << endl
               << fg::red << timestamp() << " INI file read error: "
               << e.what() << " - skipping changes" << fg::reset << endl;
      }
    });
  });

  if (daemon) {
    dashboard.log(cout) << fg::yellow
#ifndef _WIN32
         << "Running as daemon with PID " << getpid()
#else
         << "Running as daemon with PID " << getpid
#endif
         << ", will watch for changes to " << settings_path << endl
         << fg::reset << endl;

    // Graceful shutdown: run the proxy in steerable mode so that SIGINT/SIGTERM
    // (stopping the process-wide run flag, see install_signal_handlers above) can unwind it
    // cleanly. The blocking zmq::proxy() cannot be interrupted by a signal, so
    // we drive a steerable proxy from a control socket and send TERMINATE once a
    // shutdown is requested.
    zmq::socket_t controlled(context, zmq::socket_type::rep);
    controlled.bind("inproc://broker-ctrl");
    zmq::socket_t controller(context, zmq::socket_type::req);
    controller.connect("inproc://broker-ctrl");

    thread proxy_thread(proxy, ref(frontend), ref(backend), ref(controlled),
                        capture_ref);

    while (Mads::Runtime::process_running()) {
      this_thread::sleep_for(200ms);
    }

    dashboard.log(cout) << fg::green << "Shutdown requested, stopping proxy..." << fg::reset
         << endl;
    steer(controller, "TERMINATE");
    proxy_thread.join();

    stop_edit_service();
    if (discovery_retry_thread.joinable()) {
      discovery_retry_thread.join();
    }
    discovery_service.stop_advertising();
    // Stop the settings workers before terminating the context, otherwise
    // their blocking receive() would throw "Context was terminated".
    running = false;
    for (auto &t : settings_worker_threads) t.join();
    steer(settings_proxy_controller, "TERMINATE");
    settings_proxy_thread.join();
    settings_watcher.stop();
    settings_watcher_thread.join();
    controller.close();
    controlled.close();
    settings_proxy_controller.close();
    settings_proxy_controlled.close();
    // Stops the ZAP handler, whose socket would otherwise keep
    // context.close() blocked forever (as in the interactive path below).
    if (crypto)
      curve_auth_ptr = nullptr;
    if (subscription_table) subscription_table->stop();
    // Before the sockets it monitors are closed and before the context is
    // terminated: each monitor holds an inproc PAIR socket that would
    // otherwise keep zmq_ctx_term() blocked forever.
    accept_watch.stop();
    frontend.close();
    backend.close();
    settings_router.close();
    settings_dealer.close();
    context.close();
    remove_ipc_files();
    exit(EXIT_SUCCESS);
  }

  // Run interactively as a steerable proxy
  else {
    zmq::socket_t controlled(context, zmq::socket_type::rep);
    controlled.bind("inproc://broker-ctrl");
    zmq::socket_t controller(context, zmq::socket_type::req);
    controller.connect("inproc://broker-ctrl");

    // The footer starts with the loopback URL (as the startup line used to
    // say), then cycles through every address settings_urls() knows.
    vector<Dashboard::Entry> footer;
    if (auto ep = Mads::detail::parse_endpoint(settings_address);
        ep && ep->port_number())
      footer.push_back({"tcp://127.0.0.1:" + ep->port, "loopback"});
    else
      footer.push_back({settings_address, ""});
    for (auto const &[url_name, url] : settings_urls(settings_address, ipc.settings))
      if (url != footer.front().url)
        footer.push_back(
            {url, url_name == "ipc" ? "ipc, this host only" : url_name});

    thread(proxy, ref(frontend), ref(backend), ref(controlled), capture_ref)
        .detach();
    dashboard.show(footer);

    // Samples the proxy counters into the Traffic section (or, without the
    // dashboard, prints them): on the I key and, while the section is
    // shown, once a second.
    auto sample_traffic = [&]() {
      auto msg = steer(controller, "STATISTICS");
      // zmq_proxy_steerable() writes each counter as a NATIVE-endian
      // uint64_t, so these are read straight out with no byte-order
      // conversion. (Until the cppzmq migration this went through zmqpp's
      // message::get<uint64_t>(), which applied ntohll() to every integer
      // part it read; the htonll() that used to wrap each value here was
      // undoing that, not converting anything. Both are gone -- applying
      // only one of the two swaps prints 19-digit garbage.)
      vector<uint64_t> stats;
      for (size_t i = 0; i < msg.size(); i++) {
        uint64_t v = 0;
        const size_t n =
            msg.at(i).size() < sizeof(v) ? msg.at(i).size() : sizeof(v);
        std::memcpy(&v, msg.at(i).data(), n);
        stats.push_back(v);
      }
      if (stats.size() < 8) {
        dashboard.log(cerr) << fg::red << "Broker returned " << stats.size()
             << " statistics counters, expected 8" << fg::reset << endl;
        return;
      }
      array<uint64_t, 8> counters;
      copy(stats.begin(), stats.begin() + 8, counters.begin());
      dashboard.traffic(counters);
    };
    auto next_sample = chrono::steady_clock::now();

    while (running) {
      zmq::multipart_t msg;
      char c = getch();
      dashboard.tick();
      if (dashboard.traffic_shown() &&
          chrono::steady_clock::now() >= next_sample) {
        sample_traffic();
        next_sample = chrono::steady_clock::now() + 1s;
      }
      if (c == '\0')
        continue;
      switch (c) {
#ifndef _WIN32
      // On Windows, the execv() function detaches from terminal and the
      // key_press() function does not work anymore
      case 'x':
      case 'X':
        reload = true;
#endif
      case 'q':
      case 'Q':
        msg = steer(controller, "TERMINATE");
        running = false;
        break;
      // NOTE: libzmq's steering commands are inverted, so the wire command
      // sent below is the opposite of the effect it produces. In
      // libzmq 4.3.5's src/proxy.cpp:
      //
      //   if (msiz == 5 && memcmp (command, "\x05PAUSE", 6))   state = active;
      //   else if (msiz == 6 && 0 == memcmp (command, "RESUME", 6))
      //                                                        state = paused;
      //
      // The PAUSE arm is missing its `0 ==` and compares six bytes (with a
      // stray \x05) against a five-byte command, so it is always true and sets
      // `active`; the RESUME arm matches correctly but sets `paused`. Sending
      // the opposite command is what makes these keys do what they say.
      // Verified by tests/test_broker_steering.cpp, which fails if a libzmq
      // upgrade ever fixes this upstream. (The old comment here blamed zmqpp;
      // it was passing the bug through, not causing it.)
      case 'r':
      case 'R':
        msg = steer(controller, "PAUSE"); // -> state = active
        dashboard.paused(false);
        dashboard.log(cout) << "Resuming operation" << endl;
        break;
      case 'p':
      case 'P':
        msg = steer(controller, "RESUME"); // -> state = paused
        dashboard.paused(true);
        dashboard.log(cout) << "Pausing operation" << endl;
        break;
      case 'i':
      case 'I':
        if (!dashboard.active() || dashboard.toggle_traffic())
          sample_traffic();
        break;
      case 'n':
      case 'N':
        dashboard.next();
        break;
      default:
        break;
      }
    }

    dashboard.hide();
    discovery_service.stop_advertising();
    dashboard.log(cout) << fg::green << "Closing sockets..." << fg::reset << endl;
    // Before the context closes, and before a possible execv() below.
    stop_edit_service();
    running = false;
    for (auto &t : settings_worker_threads) t.join();
    steer(settings_proxy_controller, "TERMINATE");
    settings_proxy_thread.join();
    settings_watcher.stop();
    settings_watcher_thread.join();
    controller.close();
    controlled.close();
    settings_proxy_controller.close();
    settings_proxy_controlled.close();
    if (crypto)
      curve_auth_ptr = nullptr;
    if (subscription_table) subscription_table->stop();
    // Before the sockets it monitors are closed and before the context is
    // terminated: each monitor holds an inproc PAIR socket that would
    // otherwise keep zmq_ctx_term() blocked forever.
    accept_watch.stop();
    frontend.close();
    backend.close();
    settings_router.close();
    settings_dealer.close();
    context.close();
    remove_ipc_files();
    if (reload) {
      dashboard.log(cout) << fg::yellow << "Restarting..." << fg::reset << endl;
#ifdef _WIN32
      relaunch();
#else
      execv(Mads::exec_path().string().c_str(), argv);
#endif
    }
  }
  return 0;
}
