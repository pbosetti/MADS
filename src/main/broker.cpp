/*
  ____            _
 | __ ) _ __ ___ | | _____ _ __
 |  _ \| '__/ _ \| |/ / _ \ '__|
 | |_) | | | (_) |   <  __/ |
 |____/|_|  \___/|_|\_\___|_|

The broker executable: the terminal front end (dashboard, keys, daemon mode,
signals) of Mads::Broker (src/broker.hpp), which does the actual work.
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
#include "../broker.hpp"
#include "../detail/broker_probe.hpp"
#include "../detail/endpoint.hpp"
#include "../detail/keypress.hpp"
#include "../exec_path.hpp"
#include "../mads.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <cxxopts.hpp>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <rang.hpp>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <thread>
#include <toml++/toml.hpp>
#include <vector>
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
       << "Type P to pause/resume, F to restart the fleet, I for information, "
          "Q to clean quit\n"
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

  // Shows a question (e.g. "Restart the whole fleet? Y/N") in place of the
  // footer's keys; an empty text brings the keys back. Without the frame the
  // question is printed once.
  void prompt(string text) {
    std::lock_guard<std::mutex> lock(_mutex);
    _prompt = std::move(text);
    if (!_active) {
      if (!_prompt.empty())
        cout << fg::yellow << style::bold << _prompt << style::reset
             << fg::reset << endl;
      return;
    }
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
    if (!_prompt.empty())
      footer.push_back({_prompt, string(BOLD) + YELLOW});
    else
      for (auto const &[key, what] : vector<pair<string, string>>{
               {"P", _paused ? "resume" : "pause"}, {"F", "restart fleet"},
               {"I", "traffic"}, {"N", "next URL"},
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
  string _prompt; // replaces the footer's keys while not empty
  bool _show_traffic = false;
  optional<array<uint64_t, 8>> _stats;
  string _stats_time;
  deque<Line> _lines;    // for the Log section
  vector<Line> _pending; // shown on the frame, to print at hide()
  chrono::steady_clock::time_point _started = chrono::steady_clock::now();
  long long _drawn_second = -1;
};

Dashboard dashboard;

// Install SIGINT/SIGTERM handlers that request a clean shutdown by stopping
// the process-wide run flag. Used in daemon mode so a `kill`/`systemctl stop` (or CTRL-C)
// unwinds the proxy and stops advertising instead of killing the process
// abruptly. Only async-signal-safe work is done here (a store to an atomic).
void install_signal_handlers() {
  std::signal(SIGINT, [](int) { Mads::Runtime::stop_process(); });
  std::signal(SIGTERM, [](int) { Mads::Runtime::stop_process(); });
}

// SIGUSR1 (`kill -USR1 <pid>`, `systemctl kill -s USR1 mads-broker`) asks
// for a fleet restart, like the F key; the main loops poll this flag. Windows
// has no SIGUSR1: there, use `mads-broker --restart-fleet` (which works on
// every OS).
std::atomic<bool> fleet_restart_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free,
              "set from a signal handler");
void install_fleet_restart_signal() {
#ifndef _WIN32
  std::signal(SIGUSR1, [](int) { fleet_restart_requested = true; });
#endif
}

// `mads-broker --restart-fleet[=URI]`: asks a running broker, through its
// settings endpoint, to restart every remote-controlled agent.
int request_fleet_restart(string uri,
                          optional<Mads::ProbeCurveKeys> const &curve) {
  auto reply = Mads::broker_command(uri, Mads::Broker::RESTART_FLEET_CMD,
                                    3000ms, curve);
  if (reply && *reply == "ok") {
    cout << fg::green << "Fleet restart requested from the broker at " << uri
         << fg::reset << endl;
    return EXIT_SUCCESS;
  }
  cerr << fg::red
       << (reply ? "The broker at " + uri +
                       " does not know the restart_fleet command (older "
                       "than v3.1?)"
                 : "No answer from a broker at " + uri +
                       (curve ? "" : " (if it runs with --crypto, add it here too)"))
       << fg::reset << endl;
  return EXIT_FAILURE;
}

/*
  __  __       _
 |  \/  | __ _(_)_ __
 | |\/| |/ _` | | '_ \
 | |  | | (_| | | | | |
 |_|  |_|\__,_|_|_| |_|

*/

int main(int argc, char **argv) {
  bool reload = false;
  string settings_path = SETTINGS_PATH;
  filesystem::path keys_dir = filesystem::path(Mads::exec_dir("..")) / "etc";
  Options options(argv[0]);
  bool daemon = false;
  Mads::Broker::Options broker_options;

  // clang-format off
  options.add_options()
    ("s,settings", "Settings file path", value<string>())
    ("d,daemon", "Run as daemon")
    ("crypto", "Enable CURVE encryption (requires proper setup)", value<string>()->implicit_value("broker"))
    ("keys_dir", "Directory containing CURVE keypairs",
      value<string>()->implicit_value(keys_dir.string()))
    ("r,room", "Service discovery room name", value<string>()->implicit_value(MADS_SERVICE_ROOM))
    ("restart-fleet", "Ask a running broker to restart all remote-controlled agents, then exit. "
      "URI is its settings endpoint (default: settings_address from the settings file, on localhost)",
      value<string>()->implicit_value(""), "URI")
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
    broker_options.room = options_parsed["room"].as<string>();
  }
  if (options_parsed.count("crypto") != 0) {
    broker_options.crypto_key = options_parsed["crypto"].as<string>();
    if (options_parsed.count("keys_dir") != 0) {
      keys_dir = filesystem::path(options_parsed["keys_dir"].as<string>());
    }
  }

  // The settings section is the executable's name after the last '-'
  // ("mads-broker" -> [broker]).
  filesystem::path executable(argv[0]);
  string name = executable.stem().string();
  name = name.substr(name.find_last_of("-") + 1);

  broker_options.settings_path = settings_path;
  broker_options.section = name;
  broker_options.keys_dir = keys_dir;
  // As a daemon (e.g. a system service during early boot) the network may
  // not be up yet: keep retrying service discovery in the background.
  broker_options.retry_discovery = daemon;

  if (options_parsed.count("restart-fleet")) {
    string uri = options_parsed["restart-fleet"].as<string>();
    if (uri.empty()) {
      uri = BROKER_SETTINGS;
      try {
        auto cfg = toml::parse_file(settings_path);
        uri = cfg[name]["settings_address"].value_or(uri);
      } catch (const toml::parse_error &) {
        // No readable settings file: the default address it is.
      }
      // A wildcard bind address is not connectable.
      if (auto ep = Mads::detail::parse_endpoint(uri);
          ep && ep->is_tcp() && ep->host == "*")
        uri = ep->with_host("localhost").to_string();
    }
    optional<Mads::ProbeCurveKeys> curve;
    if (!broker_options.crypto_key.empty())
      curve = Mads::ProbeCurveKeys{keys_dir, "client", broker_options.crypto_key};
    return request_fleet_restart(uri, curve);
  }

  Mads::Broker broker(broker_options);
  broker.on_log = [](Mads::Broker::Severity severity, string const &text) {
    using Severity = Mads::Broker::Severity;
    const bool bad = severity == Severity::Error || severity == Severity::Warn;
    auto line = dashboard.log(bad ? cerr : cout);
    switch (severity) {
    case Severity::Error: line << fg::red; break;
    case Severity::Warn: line << fg::yellow; break;
    case Severity::Ok: line << fg::green; break;
    default: break;
    }
    line << text << fg::reset << endl;
  };
  broker.on_endpoint = [](string const &label, string const &value) {
    dashboard.endpoint(label, value);
  };
  dashboard.header(LIB_VERSION, broker_options.room);

  // In daemon mode, install the shutdown signal handlers before the (possibly
  // slow) startup so that a SIGINT/SIGTERM arriving during early startup is
  // handled gracefully rather than terminating the process.
  if (daemon) {
    install_signal_handlers();
  }
  install_fleet_restart_signal();

  try {
    broker.start();
  } catch (const exception &e) {
    dashboard.log(cerr) << fg::red << e.what() << fg::reset << endl;
    return EXIT_FAILURE;
  }

  if (daemon) {
    // print settings URI for clients (interactive mode shows them in the
    // dashboard)
    if (auto ep = Mads::detail::parse_endpoint(broker.settings_address());
        ep && ep->port_number()) {
      dashboard.log(cout) << "Settings are provided on " << style::bold
           << "tcp://127.0.0.1:" << ep->port << style::reset << style::italic
           << " (loopback)" << style::reset << endl;
    } else {
      dashboard.log(cout) << "Settings are provided on " << style::bold
           << broker.settings_address() << style::reset << endl;
    }
    if (!broker.settings_ipc().empty()) {
      dashboard.log(cout) << "Settings are provided on " << style::bold
           << broker.settings_ipc() << style::reset << style::italic
           << " (ipc, this host only)" << style::reset << endl;
    }
    dashboard.log(cout) << fg::yellow << "Running as daemon with PID "
#ifndef _WIN32
         << getpid()
#else
         << GetCurrentProcessId()
#endif
         << ", will watch for changes to " << settings_path << endl
         << fg::reset << endl;

    while (Mads::Runtime::process_running() && broker.running()) {
      if (fleet_restart_requested.exchange(false))
        broker.restart_fleet();
      this_thread::sleep_for(200ms);
    }
    // A settings worker that failed (logged by the broker) also ends up
    // here, and is reported as a failure.
    const bool failed = !broker.running();
    dashboard.log(cout) << fg::green << "Shutdown requested, stopping proxy..."
         << fg::reset << endl;
    broker.stop();
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
  }

  // Run interactively. The footer starts with the loopback URL (as the
  // startup line used to say), then cycles through every address
  // settings_urls() knows.
  vector<Dashboard::Entry> footer;
  if (auto ep = Mads::detail::parse_endpoint(broker.settings_address());
      ep && ep->port_number())
    footer.push_back({"tcp://127.0.0.1:" + ep->port, "loopback"});
  else
    footer.push_back({broker.settings_address(), ""});
  for (auto const &[url_name, url] :
       settings_urls(broker.settings_address(), broker.settings_ipc()))
    if (url != footer.front().url)
      footer.push_back(
          {url, url_name == "ipc" ? "ipc, this host only" : url_name});
  dashboard.show(footer);

  // Samples the proxy counters into the Traffic section (or, without the
  // dashboard, prints them): on the I key and, while the section is shown,
  // once a second.
  auto sample_traffic = [&]() {
    if (auto counters = broker.statistics())
      dashboard.traffic(*counters);
  };
  auto next_sample = chrono::steady_clock::now();

  bool quit = false;
  // After F, the next key answers "Restart the whole fleet? Y/N": only Y
  // goes ahead, any other key (Q included) just cancels.
  bool confirm_restart = false;
  while (!quit && broker.running()) {
    char c = getch();
    dashboard.tick();
    if (fleet_restart_requested.exchange(false))
      broker.restart_fleet();
    if (dashboard.traffic_shown() &&
        chrono::steady_clock::now() >= next_sample) {
      sample_traffic();
      next_sample = chrono::steady_clock::now() + 1s;
    }
    if (c == '\0')
      continue;
    if (confirm_restart) {
      confirm_restart = false;
      dashboard.prompt("");
      if (c == 'y' || c == 'Y')
        broker.restart_fleet();
      else
        dashboard.log(cout) << "Fleet restart cancelled" << endl;
      continue;
    }
    switch (c) {
#ifndef _WIN32
    // On Windows, the execv() function detaches from terminal and the
    // key_press() function does not work anymore
    case 'x':
    case 'X':
      reload = true;
      [[fallthrough]];
#endif
    case 'q':
    case 'Q':
      quit = true;
      break;
    case 'p':
    case 'P':
      if (broker.paused()) {
        broker.resume();
        dashboard.log(cout) << "Resuming operation" << endl;
      } else {
        broker.pause();
        dashboard.log(cout) << "Pausing operation" << endl;
      }
      dashboard.paused(broker.paused());
      break;
    case 'f':
    case 'F':
      confirm_restart = true;
      dashboard.prompt("Restart the whole fleet? Y/N");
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
  dashboard.log(cout) << fg::green << "Closing sockets..." << fg::reset << endl;
  // Before a possible execv() below.
  broker.stop();
  if (reload) {
    dashboard.log(cout) << fg::yellow << "Restarting..." << fg::reset << endl;
#ifdef _WIN32
    relaunch();
#else
    execv(Mads::exec_path().string().c_str(), argv);
#endif
  }
  return 0;
}
