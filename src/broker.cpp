/*
  ____            _
 | __ ) _ __ ___ | | _____ _ __
 |  _ \| '__/ _ \| |/ / _ \ '__|
 | |_) | | | (_) |   <  __/ |
 |____/|_|  \___/|_|\_\___|_|

Mads::Broker: see broker.hpp. The terminal front end is src/main/broker.cpp.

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
#include "broker.hpp"
#include "curve.hpp"
#include "detail/broker_ipc.hpp"
#include "detail/endpoint.hpp"
#include "detail/fd_limit.hpp"
#include "detail/socket_options.hpp"
#include "detail/wire_format.hpp"
#include "exec_path.hpp"
#include "ini/remote_edit.hpp"
#include "service_discovery.hpp"
#include "socket_monitor.hpp"
#include "watcher.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <thread>
#include <toml++/toml.hpp>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>
// clang-format on

using namespace std;
using namespace std::chrono_literals;

namespace Mads {

namespace {

using Severity = Broker::Severity;
using LogFn = function<void(Severity, string const &)>;

// One log record: `log(Severity::Warn) << "a" << x << endl;` hands the whole
// text to the sink when the full expression ends (trailing newlines dropped).
class LogLine {
public:
  LogLine(LogFn const &sink, Severity severity)
      : _sink(sink), _severity(severity) {}
  ~LogLine() {
    string text = _buf.str();
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.pop_back();
    if (text.empty())
      return;
    try {
      _sink(_severity, text);
    } catch (...) {
      // A failing sink must not take the broker thread down with it.
    }
  }
  LogLine(LogLine const &) = delete;
  LogLine &operator=(LogLine const &) = delete;
  template <typename T> LogLine &operator<<(T const &value) {
    _buf << value;
    return *this;
  }
  LogLine &operator<<(ostream &(*manipulator)(ostream &)) {
    _buf << manipulator;
    return *this;
  }

private:
  LogFn const &_sink;
  Severity _severity;
  ostringstream _buf;
};

LogLine log_to(LogFn const &sink, Severity severity) {
  return LogLine(sink, severity);
}

string timestamp() {
  auto now = chrono::system_clock::now();
  auto in_time_t = chrono::system_clock::to_time_t(now);
  stringstream ss;
  ss << put_time(localtime(&in_time_t), "[%Y-%m-%d %H:%M:%S] ");
  return ss.str();
}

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

  void start_reporting(uint64_t fd_soft_limit, LogFn const &sink) {
    if (_watched.empty())
      return;
    _running = true;
    _thread = thread([this, fd_soft_limit, &sink]() {
      report_loop(fd_soft_limit, sink);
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

  void report_loop(uint64_t fd_soft_limit, LogFn const &sink) {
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
          log_to(sink, Severity::Error)
              << timestamp()
              << "OUT OF FILE DESCRIPTORS: refused an agent connection on "
              << address << "." << endl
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
              << "  file, or LimitNOFILE= in the systemd unit, to raise it.";
        } else {
          log_to(sink, Severity::Error)
              << timestamp() << "Refused an inbound connection on " << address
              << ": " << std::strerror(last_errno);
        }
        continue;
      }

      // Already explained once. Roll the rest up rather than let a listener
      // that re-fires continuously scroll the explanation off the screen.
      if (chrono::steady_clock::now() >= next_summary) {
        log_to(sink, Severity::Error)
            << timestamp() << fresh << " more inbound connection(s) refused"
            << (exhausted ? " (out of file descriptors)" : "");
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

std::string read_settings_file(std::string const &settings_path) {
  std::ifstream t(settings_path);
  std::stringstream buffer;
  buffer << t.rdbuf();
  return buffer.str();
}

// Reads the editor public keys of the remote-edit service: the first line of
// every `*.pub` file in `dir`. Malformed files (not a 40 character Z85 key)
// are reported and skipped, so a stray file can never widen the allowlist.
std::set<std::string> load_editor_keys(filesystem::path const &dir,
                                       LogFn const &sink) {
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
      log_to(sink, Severity::Warn) << "Ignoring editor key "
                                << entry.path().string()
                                << " (not a Z85 public key)";
      continue;
    }
    keys.insert(line);
  }
  return keys;
}

namespace Remote = Mads::Ini::Remote;

} // namespace

/*
  ___                 _
 |_ _|_ __ ___  _ __ | |
  | || '_ ` _ \| '_ \| |
  | || | | | | | |_) | |
 |___|_| |_| |_| .__/|_|
               |_|
*/

struct Broker::Impl {
  Impl(Broker &owner, Options options)
      : owner(owner), opts(std::move(options)),
        discovery_service(MADS_SERVICE_PORT) {
    if (opts.keys_dir.empty())
      opts.keys_dir = filesystem::path(Mads::exec_dir("..")) / "etc";
    service_info.room = opts.room;
    service_info.encrypted = false;
  }

  LogLine log(Severity severity) { return LogLine(log_fn, severity); }

  void emit(Severity severity, string const &text) {
    if (owner.on_log) {
      owner.on_log(severity, text);
      return;
    }
    std::lock_guard<std::mutex> lock(default_log_mutex);
    (severity >= Severity::Warn ? cerr : cout) << text << endl;
  }

  void endpoint(string const &label, string const &value) {
    if (owner.on_endpoint)
      owner.on_endpoint(label, value);
  }

  void start();
  void start_remote_edit();
  void settings_worker();
  bool try_start_discovery(bool quiet);
  void stop();

  // Called on every orderly exit path: libzmq does not remove the socket
  // files on close (see detail/broker_ipc.hpp). A crash leaves stale files,
  // which the next broker's bind() replaces.
  void remove_ipc_files() {
    frontend_ipc_file.remove();
    backend_ipc_file.remove();
    settings_ipc_file.remove();
  }
  void report_ipc_warnings() {
    for (auto const &w : ipc.warnings)
      log(Severity::Warn) << "ipc: " << w;
    ipc.warnings.clear();
  }

  Broker &owner;
  Options opts;
  LogFn log_fn = [this](Severity s, string const &t) { emit(s, t); };
  std::mutex default_log_mutex;

  bool started = false, stopped = false;
  std::atomic<bool> running{false};
  std::atomic<bool> is_paused{false};

  toml::table config;
  string name; // settings section
  bool crypto = false;
  unsigned int timecode_fps = MADS_FPS;
  string frontend_address, backend_address, settings_address;
  uint64_t fd_soft_limit = 0;
  ServiceDiscovery discovery_service;
  ServiceDiscovery::ServiceInfo service_info;

  zmq::context_t context;
  zmq::socket_t frontend, backend;
  unique_ptr<Mads::CurveAuth> curve_auth;
  Mads::detail::BrokerIpcConfig ipc;
  Mads::detail::IpcSocketFile frontend_ipc_file, backend_ipc_file,
      settings_ipc_file;
  AcceptWatch accept_watch;
  unique_ptr<SubscriptionTable> subscription_table;
  zmq::socket_ref capture_ref;

  string settings_workers_endpoint = "inproc://mads-broker-settings-workers";
  zmq::socket_t settings_router, settings_dealer;
  zmq::socket_t settings_proxy_controlled, settings_proxy_controller;
  thread settings_proxy_thread;
  string transport_reply;
  vector<thread> settings_worker_threads;

  unique_ptr<Remote::EditService> edit_service;
  vector<Remote::Listener> edit_listeners;
  std::atomic<bool> edit_running{false};
  thread edit_thread;

  // The settings text served to agents and the parsed settings the workers
  // look attachments up in. Replaced as a whole under ini_table_mutex by the
  // watcher, so a worker always sees one consistent version (and keeps it
  // alive through its shared_ptr copy).
  string ini_table;
  shared_ptr<const toml::table> attachment_config;
  std::mutex ini_table_mutex;

  thread discovery_retry_thread;
  chrono::milliseconds discovery_interval{1000};
  unique_ptr<Mads::Watcher> settings_watcher;
  thread settings_watcher_thread;

  // The frontend/backend proxy and its steering pair. steer_mutex serialises
  // the REQ socket (pause/resume/statistics/TERMINATE come from any thread).
  zmq::socket_t controlled, controller;
  thread proxy_thread;
  std::mutex steer_mutex;

  // The broker's own publisher on the frontend, for CONTROL_TOPIC commands
  // (restart_fleet()); used from any thread, hence the mutex.
  zmq::socket_t control_pub;
  std::mutex control_mutex;
};

void Broker::Impl::start() {
  started = true;
  name = opts.section;
  log(Severity::Info) << "Reading settings from " << opts.settings_path << " ["
                      << name << "]";
  endpoint("Settings file", opts.settings_path);
  endpoint("Security", "off (plain tcp)");

  try {
    config = toml::parse_file(opts.settings_path);
  } catch (const toml::parse_error &err) {
    ostringstream msg;
    msg << "Cannot open settings file " << opts.settings_path << ", " << err;
    throw runtime_error(msg.str());
  }

  crypto = !opts.crypto_key.empty();
  if (crypto) {
    log(Severity::Info) << "Enabling CURVE encryption for broker sockets"
                        << endl
                        << "  Searching for keys in " << opts.keys_dir.string()
                        << endl
                        << "  Broker key name: " << opts.crypto_key
                        << "[.key|.pub]";
    service_info.encrypted = true;
    endpoint("Security", "CURVE, broker key '" + opts.crypto_key + "'");
  }

  timecode_fps = config["agents"]["timecode_fps"].value_or(MADS_FPS);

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
      log(Severity::Warn) << "Not advertising the " << role << " address "
                          << address
                          << " (not a tcp address with a numeric port)";
  }
  service_info.prefer_loopback_for_local_services =
      config[name]["prefer_loopback_for_local_services"].value_or(true);

  // ZMQ_DEVELOPMENT.md §1.2: one I/O thread is the libzmq default, so an
  // unedited mads.ini creates the context exactly as before. A bad value in
  // the ini file should not stop the broker from starting, so clamp rather
  // than throw.
  int io_threads = config[name]["io_threads"].value_or(1);
  if (io_threads < 1) {
    log(Severity::Warn) << "Invalid [broker] io_threads = " << io_threads
                        << ", clamping to 1";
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
  if (!fd_plan.message.empty())
    log(fd_plan.warn ? Severity::Warn : Severity::Info) << fd_plan.message;
  if (!fd_outcome.error.empty())
    log(Severity::Error) << "Could not set the open-file limit: "
                         << fd_outcome.error;
  fd_soft_limit = fd_outcome.limits.soft;
  endpoint("Runtime", "io_threads " + to_string(io_threads) +
                          ", open files " + to_string(fd_soft_limit));

  // ZMQ_DEVELOPMENT.md §2.2: off by default. See SubscriptionTable's comment
  // above for the cost this opts into.
  const bool subscription_table_enabled =
      config[name]["subscription_table"].value_or(false);

  // Create broker sockets
  context.set(zmq::ctxopt::io_threads, io_threads);
  frontend = zmq::socket_t(context, zmq::socket_type::xsub);
  backend = zmq::socket_t(context, zmq::socket_type::xpub);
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
    curve_auth = make_unique<Mads::CurveAuth>(context);
    if (whitelist) {
      whitelist->for_each([&](const toml::node &n) {
        if (toml::is_string<decltype(n)>) {
          curve_auth->allowed_ips.push_back(n.as_string()->get());
        }
      });
    }
    curve_auth->setup_auth(verbose ? Mads::auth_verbose::on
                                   : Mads::auth_verbose::off);
    try {
      curve_auth->fetch_public_keys(opts.keys_dir);
    } catch (const runtime_error &e) {
      throw runtime_error(string("Error setting up CURVE authentication: ") +
                          e.what());
    }
    curve_auth->setup_curve_server(frontend, opts.crypto_key);
    curve_auth->setup_curve_server(backend, opts.crypto_key);
  }

  // Local transport (detail/transport.hpp, detail/broker_ipc.hpp): each
  // socket is bound a second time on an ipc:// endpoint, so agents on this
  // host can skip the loopback tcp stack. An ipc problem only costs the ipc
  // endpoint (which is then not offered to agents); tcp service is unaffected.
  // The CURVE server setup and socket options above are per socket, so they
  // apply to the ipc endpoints too.
  ipc = Mads::detail::resolve_broker_ipc(config[name], frontend_address,
                                         backend_address, settings_address);
  // Kernel buffers for the ipc endpoints only (ipc_sndbuf/ipc_rcvbuf).
  const auto ipc_buffers =
      Mads::detail::IpcBuffers::resolve(config["agents"], config[name]);
  report_ipc_warnings();
  // A socket has a single monitor, which sees the accept failures of every
  // endpoint bound on it, so each AcceptWatch label names both endpoints.
  auto watch_label = [](string const &tcp, string const &ipc_endpoint) {
    return ipc_endpoint.empty() ? tcp : tcp + " / " + ipc_endpoint;
  };

  // AcceptWatch is attached before the binds below, per SocketMonitor's
  // ordering contract.
  try {
    log(Severity::Info) << "Binding broker frontend (XSUB) at "
                        << frontend_address;
    accept_watch.watch(frontend, watch_label(frontend_address, ipc.frontend));
    frontend.bind(frontend_address);
    if (Mads::detail::bind_broker_ipc(frontend, ipc.frontend,
                                      frontend_ipc_file, ipc.warnings,
                                      ipc_buffers))
      log(Severity::Info) << "Binding broker frontend (XSUB) at "
                          << ipc.frontend;
    log(Severity::Info) << "Binding broker backend (XPUB) at "
                        << backend_address;
    accept_watch.watch(backend, watch_label(backend_address, ipc.backend));
    backend.bind(backend_address);
    if (Mads::detail::bind_broker_ipc(backend, ipc.backend, backend_ipc_file,
                                      ipc.warnings, ipc_buffers))
      log(Severity::Info) << "Binding broker backend (XPUB) at "
                          << ipc.backend;
    report_ipc_warnings();
    endpoint("Frontend (XSUB)",
             frontend_address +
                 (ipc.frontend.empty() ? "" : "  " + ipc.frontend));
    endpoint("Backend (XPUB)",
             backend_address + (ipc.backend.empty() ? "" : "  " + ipc.backend));
  } catch (const zmq::error_t &e) {
    throw runtime_error("ZMQ error, could not bind broker sockets: " +
                        explain_zmq_error(e, fd_soft_limit));
  }

  // frontend_address is a bind address (e.g. "tcp://*:9090"), not
  // connectable, so the broker's own publishers (the subscription table)
  // need an endpoint of their own to join the frontend on. That used to be
  // loopback TCP on the same port, which silently published nothing whenever
  // --crypto was on: with CURVE the frontend is a CURVE *server*, and such a
  // publisher carries no client keys, so libzmq dropped it during the ZMTP
  // handshake -- before a single frame was exchanged and without any error
  // the broker could report. A second, inproc bind fixes that for good:
  // libzmq wires inproc peers together as a direct pipe pair
  // (socket_base_t::connect() creates them with no engine and therefore no
  // security mechanism), so this path behaves identically with and without
  // encryption, and skips a pointless encrypt/decrypt round through the
  // loopback interface either way.
  const string frontend_inproc = "inproc://mads-broker-frontend";
  frontend.bind(frontend_inproc);
  // Connected now, long before anyone calls restart_fleet(), so that the
  // fleet's subscriptions have reached it by then: a PUB silently drops
  // whatever it sends before a matching subscription arrives.
  control_pub = zmq::socket_t(context, zmq::socket_type::pub);
  control_pub.set(zmq::sockopt::linger, 0);
  control_pub.connect(frontend_inproc);

  // ZMQ_DEVELOPMENT.md §2.2: bound (not just constructed) before the proxy
  // thread starts below, so its socket_ref is ready wherever `proxy()` is
  // invoked. subscription_table itself stays unconstructed -- no capture
  // socket exists at all -- when the setting is off.
  if (subscription_table_enabled) {
    subscription_table = make_unique<SubscriptionTable>();
    capture_ref =
        subscription_table->bind(context, "inproc://mads-broker-capture");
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
    log(Severity::Warn) << "Invalid [broker] settings_workers = "
                        << settings_workers << ", clamping to 1";
    settings_workers = 1;
  }

  // Assigned inside the try rather than constructed in place: creating a
  // socket allocates its mailbox, which is where a too-low descriptor limit
  // kills the broker, and the handler must explain that instead of letting a
  // bare zmq::error_t through.
  bool settings_ipc_bound = false;
  try {
    settings_router = zmq::socket_t(context, zmq::socket_type::router);
    if (crypto)
      curve_auth->setup_curve_server(settings_router, opts.crypto_key);
    socket_options.apply(settings_router);
    accept_watch.watch(settings_router,
                       watch_label(settings_address, ipc.settings));
    settings_router.bind(settings_address);
    settings_ipc_bound = Mads::detail::bind_broker_ipc(
        settings_router, ipc.settings, settings_ipc_file, ipc.warnings,
        ipc_buffers);
  } catch (const zmq::error_t &e) {
    throw runtime_error("ZMQ error, could not bind broker settings socket: " +
                        explain_zmq_error(e, fd_soft_limit));
  }
  accept_watch.start_reporting(fd_soft_limit, log_fn);
  log(Severity::Info) << "Binding broker shared settings (ROUTER, "
                      << settings_workers << " worker"
                      << (settings_workers == 1 ? "" : "s") << ") at "
                      << settings_address;
  if (settings_ipc_bound)
    log(Severity::Info) << "Binding broker shared settings (ROUTER) at "
                        << ipc.settings;
  report_ipc_warnings();
  endpoint("Settings (ROUTER)",
           settings_address + (settings_ipc_bound ? "  " + ipc.settings : "") +
               "  (" + to_string(settings_workers) + " worker" +
               (settings_workers == 1 ? "" : "s") + ")");

  // Reply to the `transport` command, fixed once the binds above are done:
  // an endpoint that failed to bind has been cleared, so it is not offered.
  transport_reply = Mads::detail::transport_reply(ipc, crypto);

  try {
    settings_dealer = zmq::socket_t(context, zmq::socket_type::dealer);
    settings_dealer.bind(settings_workers_endpoint);

    // Steerable so shutdown can TERMINATE it deterministically, exactly like
    // the frontend/backend proxy below.
    settings_proxy_controlled = zmq::socket_t(context, zmq::socket_type::rep);
    settings_proxy_controlled.bind("inproc://mads-broker-settings-proxy-ctrl");
    settings_proxy_controller = zmq::socket_t(context, zmq::socket_type::req);
    settings_proxy_controller.connect(
        "inproc://mads-broker-settings-proxy-ctrl");
  } catch (const zmq::error_t &e) {
    throw runtime_error(
        "ZMQ error, could not create broker settings sockets: " +
        explain_zmq_error(e, fd_soft_limit));
  }
  settings_proxy_thread =
      thread(proxy, ref(settings_router), ref(settings_dealer),
             ref(settings_proxy_controlled), zmq::socket_ref());

  start_remote_edit();

  ini_table = read_settings_file(opts.settings_path);
  attachment_config = make_shared<const toml::table>(config);

  running = true;
  settings_worker_threads.reserve(settings_workers);
  for (int i = 0; i < settings_workers; ++i)
    settings_worker_threads.emplace_back([this] { settings_worker(); });

  log(Severity::Info) << "Timecode FPS: " << timecode_fps;
  endpoint("Timecode", to_string(timecode_fps) + " fps");

  discovery_interval = chrono::milliseconds(
      config[name]["discovery_interval_ms"].value_or(1000));
  endpoint("Discovery", "disabled");
  // Background retry: when started as a daemon (e.g. as a system service during
  // early boot) the network may not be up yet. Keep trying to open the
  // advertising sockets every 5 seconds until it succeeds, so that advertising
  // eventually starts on its own. Otherwise we just warn once.
  constexpr auto discovery_retry_interval = 5s;
  if (!try_start_discovery(false)) {
    if (opts.retry_discovery) {
      log(Severity::Warn) << "Will keep retrying every "
                          << discovery_retry_interval.count()
                          << "s in the background";
      discovery_retry_thread = thread([this, discovery_retry_interval]() {
        while (running && !discovery_service.is_advertising()) {
          // Interruptible sleep so shutdown is not delayed by up to 5s.
          for (auto waited = 0ms; waited < discovery_retry_interval && running;
               waited += 100ms)
            this_thread::sleep_for(100ms);
          if (!running || try_start_discovery(true))
            break;
        }
      });
    } else {
      log(Severity::Warn) << "Service discovery will be disabled";
    }
  }

  if (edit_service) {
    edit_running = true;
    edit_thread = thread([this]() {
      try {
        Remote::serve(context, edit_listeners, *edit_service, edit_running);
      } catch (const exception &e) {
        // Never fatal: the broker carries on without the editing service.
        log(Severity::Error) << timestamp()
                             << "Settings editing unavailable: " << e.what();
      }
    });
  }

  settings_watcher = make_unique<Mads::Watcher>(opts.settings_path, 1s);
  settings_watcher_thread = thread([this]() {
    settings_watcher->watch([this](const std::string &file_name) {
      string ini_tmp = read_settings_file(opts.settings_path);
      try {
        auto parsed = make_shared<const toml::table>(toml::parse(ini_tmp));
        {
          std::lock_guard<std::mutex> lock(ini_table_mutex);
          ini_table = ini_tmp;
          attachment_config = std::move(parsed);
        }
        log(Severity::Warn) << timestamp() << "Reloading settings "
                            << file_name << "... done.";
      } catch (const exception &e) {
        log(Severity::Error) << timestamp() << "Reloading settings "
                             << file_name << "... INI file read error: "
                             << e.what() << " - skipping changes";
      }
    });
  });

  // The frontend/backend proxy, steerable so that pause/resume/statistics
  // and an orderly TERMINATE are possible: the blocking zmq::proxy() cannot
  // be interrupted.
  controlled = zmq::socket_t(context, zmq::socket_type::rep);
  controlled.bind("inproc://broker-ctrl");
  controller = zmq::socket_t(context, zmq::socket_type::req);
  controller.connect("inproc://broker-ctrl");
  proxy_thread = thread(proxy, ref(frontend), ref(backend), ref(controlled),
                        capture_ref);
}

// Remote settings editing (src/ini/remote_edit.hpp), opt-in. The ipc
// listener is plaintext and guarded by the owner-only ipc directory; the
// tcp one only exists with --crypto, is a CURVE server with the broker's
// own keypair, and admits ONLY the editor keys of editors_dir (a separate
// ZAP domain: a bus key cannot edit). Any doubt means no listener.
void Broker::Impl::start_remote_edit() {
  if (!config[name]["remote_edit"].value_or(false))
    return;
  const string edit_address =
      config[name]["edit_address"].value_or("tcp://*:9094"s);
  auto edit_ep = Mads::detail::parse_endpoint(edit_address);
  int edit_port = 0;
  if (edit_ep && edit_ep->is_tcp() && edit_ep->port_number())
    edit_port = *edit_ep->port_number();
  else
    log(Severity::Warn) << "remote_edit: edit_address " << edit_address
                        << " is not a tcp address with a numeric port; no "
                           "tcp listener";

  // ipc: same on/off switch as the bus sockets' ipc.
  if (config[name]["ipc"].value_or(Mads::detail::BROKER_IPC_DEFAULT) &&
      Mads::detail::zmq_has_ipc()) {
    string edit_ipc = config[name]["edit_ipc"].value_or(""s);
    try {
      if (!edit_ipc.empty()) {
        auto e = Mads::detail::parse_endpoint(edit_ipc);
        if (!e || !e->is_ipc()) {
          log(Severity::Warn) << "remote_edit: edit_ipc = \"" << edit_ipc
                              << "\" is not an ipc:// endpoint; ignored";
          edit_ipc.clear();
        }
      } else if (edit_port > 0) {
        edit_ipc = Remote::local_endpoint(
            edit_port, filesystem::path(config[name]["ipc_dir"].value_or(""s)));
      }
    } catch (const exception &e) {
      log(Severity::Warn) << "remote_edit: no ipc endpoint: " << e.what();
      edit_ipc.clear();
    }
    if (!edit_ipc.empty()) {
      edit_listeners.push_back({edit_ipc, std::nullopt});
      endpoint("Editing (ipc)", edit_ipc + "  (this host only)");
      log(Severity::Info) << "Settings editing on " << edit_ipc
                          << " (ipc, this host only)";
    }
  }

  // tcp: CURVE and/or the editing password (see remote_edit.hpp for the
  // access-control table). A password file that exists but cannot be used
  // counts as "no password": the tcp listener is never weakened by it.
  optional<Remote::PasswordVerifier> verifier;
  if (edit_port > 0) {
    filesystem::path password_file =
        config[name]["edit_password_file"].value<string>()
            ? filesystem::path(
                  *config[name]["edit_password_file"].value<string>())
            : Remote::password_file_for(opts.settings_path);
    try {
      vector<string> password_warnings;
      verifier = Remote::read_password_file(password_file, &password_warnings);
      for (auto const &w : password_warnings)
        log(Severity::Warn) << "remote_edit: " << w;
    } catch (const exception &e) {
      log(Severity::Error) << "remote_edit: unusable password file "
                           << password_file.string() << ": " << e.what()
                           << " -- treating it as no password";
    }
  }
  if (edit_port > 0) {
    const bool password = verifier.has_value();
    if (!crypto && !password) {
      log(Severity::Warn)
          << "remote_edit over tcp needs --crypto or an editing password "
             "(mads ini --set-password): serving the ipc endpoint only";
    } else if (!crypto) {
      // Development mode: no CURVE, the password alone gates the listener.
      edit_listeners.push_back({edit_address, std::nullopt, true});
      endpoint("Editing (tcp)", edit_address + "  (password, NOT encrypted)");
      service_info.ports[Remote::kDiscoveryPortName] = edit_port;
      log(Severity::Warn)
          << "Settings editing on " << edit_address
          << " (password, NOT encrypted: development/trusted networks only)";
    } else {
      try {
        filesystem::path editors_dir =
            config[name]["editors_dir"].value<string>()
                ? filesystem::path(*config[name]["editors_dir"].value<string>())
                : opts.keys_dir / "editors";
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
            log(Severity::Warn) << "Created the editors folder "
                                << editors_dir.string()
                                << ": copy editor public keys (*.pub) there "
                                   "and restart the broker";
          } else if (ec) {
            log(Severity::Warn) << "Cannot create the editors folder "
                                << editors_dir.string() << ": "
                                << ec.message();
          }
        }
        auto allowed = load_editor_keys(editors_dir, log_fn);
        const char *kind = "editor";
        if (allowed.empty() && password) {
          // The password is the second factor: bus keys may then connect.
          allowed = curve_auth->client_public_keys();
          kind = "bus";
        }
        if (allowed.empty()) {
          log(Severity::Warn) << "remote_edit: no editor keys (*.pub) in "
                              << editors_dir.string() << "; no tcp listener";
        } else {
          auto kp = curve_auth->load_server_keypair(opts.crypto_key);
          // Before binding: the domain exists in the ZAP handler first.
          curve_auth->configure_domain_curve(Remote::kZapDomain, allowed);
          edit_listeners.push_back(
              {edit_address, Remote::ServerKeys{kp.public_key, kp.secret_key},
               password});
          service_info.ports[Remote::kDiscoveryPortName] = edit_port;
          const string what = "CURVE, " + to_string(allowed.size()) + " " +
                              kind + " key" +
                              (allowed.size() == 1 ? "" : "s") +
                              (password ? ", password" : "");
          endpoint("Editing (tcp)", edit_address + "  (" + what + ")");
          log(Severity::Info) << "Settings editing on " << edit_address
                              << " (" << what << ")";
        }
      } catch (const exception &e) {
        log(Severity::Warn) << "remote_edit: no tcp listener: " << e.what();
      }
    }
  }

  if (edit_listeners.empty()) {
    log(Severity::Warn) << "remote_edit is on but no endpoint is available";
  } else {
    edit_service = make_unique<Remote::EditService>(
        opts.settings_path,
        static_cast<size_t>(
            std::max<int64_t>(0, config[name]["edit_backups"].value_or(10))),
        verifier);
    edit_service->log = [this](string const &line) {
      log(Severity::Warn) << timestamp() << "Settings editing: " << line;
    };
  }
}

// Each worker's REP loop body is the pre-ROUTER handler verbatim: same
// commands, same frame layout, same check_version() handling.
void Broker::Impl::settings_worker() {
  // Everything below runs on its own thread, so an escaping zmq::error_t
  // would reach std::terminate rather than any handler in start(). Creating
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
      if (!msg.recv(settings))
        continue;
      if (msg.size() < 2) {
        log(Severity::Error) << timestamp()
                             << "Received malformed message from agent, "
                             << "expected at least 2 parts";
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
          log(Severity::Error)
              << timestamp()
              << "Received settings request from agent with wrong version: "
              << agent_version << " (vs. " << Mads::version() << ")";
        } else {
          log(Severity::Info) << timestamp() << "Sending settings to agent "
                              << agent_name << " (" << agent_version << ")";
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
              log(Severity::Error) << timestamp()
                                   << "Attachment path does not exist: "
                                   << attachment_path;
            } else {
              ifstream attachment_file(attachment_path,
                                       ios::in | ios::binary);
              stringstream attachment_content;
              log(Severity::Warn)
                  << timestamp()
                  << "  Attaching binary object: " << attachment_path << " ("
                  << filesystem::file_size(attachment_path) << " bytes)";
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
      } else if (cmd == Broker::RESTART_FLEET_CMD) {
        // From `mads-broker --restart-fleet` (or any client of the settings
        // port, which is no more than any agent can already do by
        // publishing on CONTROL_TOPIC itself). A broker predating the
        // command replies a bare [Mads::version()] instead of "ok".
        log(Severity::Info) << timestamp() << "Fleet restart requested by "
                            << agent_name;
        owner.restart_fleet();
        settings.send(zmq::str_buffer("ok"), zmq::send_flags::none);
      } else if (cmd == Mads::detail::TRANSPORT_CMD) {
        // One frame of JSON (detail/transport.hpp). A broker predating
        // this command falls into the branch below instead and replies a
        // bare [Mads::version()], which agents read as "no ipc offered".
        settings.send(zmq::buffer(transport_reply), zmq::send_flags::none);
      } else {
        log(Severity::Warn) << timestamp() << "Got unexpected command "
                            << cmd;
        content.send(settings);
      }
    }
    settings.close();
  } catch (const zmq::error_t &e) {
    // Composed into one string and written with a single << : every worker
    // hits this at the same moment, and separate << calls from each thread
    // interleave into an unreadable braid of half-messages.
    log(Severity::Error) << timestamp() + "Settings worker stopped: " +
                                explain_zmq_error(e, fd_soft_limit);
    // A worker that cannot open its socket leaves agents unable to fetch
    // settings at all, so this is a fatal failure, not a degraded mode. Only
    // this broker stops: an embedded one must not stop its host process.
    running = false;
  }
}

// Attempts to start advertising once. Returns true on success. On failure
// (e.g. the network is not up yet) it returns false and, unless quiet, logs
// a warning. start_advertising() throws when there are no broadcast-capable
// interfaces, which is exactly the situation we want to keep retrying from.
bool Broker::Impl::try_start_discovery(bool quiet) {
  try {
    discovery_service.start_advertising(service_info, discovery_interval);
    endpoint("Discovery", "UDP port " + to_string(MADS_SERVICE_PORT) +
                              ", room '" + service_info.room + "'");
    log(Severity::Info) << "Advertising service on UDP discovery port "
                        << MADS_SERVICE_PORT << " with room name '"
                        << service_info.room << "'";
    return true;
  } catch (const runtime_error &e) {
    if (!quiet)
      log(Severity::Error) << "Error starting service discovery: " << e.what();
    return false;
  }
}

void Broker::Impl::stop() {
  if (!started || stopped)
    return;
  stopped = true;
  running = false;
  {
    std::lock_guard<std::mutex> lock(steer_mutex);
    if (proxy_thread.joinable()) {
      steer(controller, "TERMINATE");
      proxy_thread.join();
    }
  }
  // Joins the service thread (which removes its ipc socket file on return).
  edit_running = false;
  if (edit_thread.joinable())
    edit_thread.join();
  // The settings workers and the discovery retry loop saw `running` go
  // false above; join them before terminating the context, otherwise a
  // blocking receive() would throw "Context was terminated".
  if (discovery_retry_thread.joinable())
    discovery_retry_thread.join();
  discovery_service.stop_advertising();
  for (auto &t : settings_worker_threads)
    t.join();
  if (settings_proxy_thread.joinable()) {
    steer(settings_proxy_controller, "TERMINATE");
    settings_proxy_thread.join();
  }
  if (settings_watcher) {
    settings_watcher->stop();
    if (settings_watcher_thread.joinable())
      settings_watcher_thread.join();
  }
  controller.close();
  controlled.close();
  {
    std::lock_guard<std::mutex> lock(control_mutex);
    control_pub.close();
  }
  settings_proxy_controller.close();
  settings_proxy_controlled.close();
  // Stops the ZAP handler, whose socket would otherwise keep context.close()
  // blocked forever.
  curve_auth = nullptr;
  if (subscription_table)
    subscription_table->stop();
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
}

/*
  ____        _     _ _
 |  _ \ _   _| |__ | (_) ___
 | |_) | | | | '_ \| | |/ __|
 |  __/| |_| | |_) | | | (__
 |_|    \__,_|_.__/|_|_|\___|
*/

Broker::Broker(Options options)
    : _impl(make_unique<Impl>(*this, std::move(options))) {}

Broker::~Broker() {
  try {
    stop();
  } catch (...) {
  }
}

void Broker::start() {
  if (_impl->started)
    throw runtime_error("Mads::Broker::start() can only be called once");
  try {
    _impl->start();
  } catch (...) {
    _impl->stop();
    throw;
  }
}

void Broker::stop() { _impl->stop(); }

bool Broker::running() const { return _impl->running; }

// NOTE: libzmq's steering commands are inverted, so the wire command sent
// below is the opposite of the effect it produces. In libzmq 4.3.5's
// src/proxy.cpp:
//
//   if (msiz == 5 && memcmp (command, "\x05PAUSE", 6))   state = active;
//   else if (msiz == 6 && 0 == memcmp (command, "RESUME", 6))
//                                                        state = paused;
//
// The PAUSE arm is missing its `0 ==` and compares six bytes (with a stray
// \x05) against a five-byte command, so it is always true and sets `active`;
// the RESUME arm matches correctly but sets `paused`. Sending the opposite
// command is what makes pause() and resume() do what they say. Verified by
// tests/test_broker_steering.cpp, which fails if a libzmq upgrade ever fixes
// this upstream.
void Broker::pause() {
  std::lock_guard<std::mutex> lock(_impl->steer_mutex);
  if (!_impl->proxy_thread.joinable())
    return;
  steer(_impl->controller, "RESUME"); // -> state = paused
  _impl->is_paused = true;
}

void Broker::resume() {
  std::lock_guard<std::mutex> lock(_impl->steer_mutex);
  if (!_impl->proxy_thread.joinable())
    return;
  steer(_impl->controller, "PAUSE"); // -> state = active
  _impl->is_paused = false;
}

bool Broker::paused() const { return _impl->is_paused; }

std::optional<std::array<std::uint64_t, 8>> Broker::statistics() {
  zmq::multipart_t msg;
  {
    std::lock_guard<std::mutex> lock(_impl->steer_mutex);
    if (!_impl->proxy_thread.joinable())
      return std::nullopt;
    msg = steer(_impl->controller, "STATISTICS");
  }
  // zmq_proxy_steerable() writes each counter as a NATIVE-endian uint64_t, so
  // these are read straight out with no byte-order conversion. (Until the
  // cppzmq migration this went through zmqpp's message::get<uint64_t>(),
  // which applied ntohll() to every integer part it read; the htonll() that
  // used to wrap each value here was undoing that, not converting anything.
  // Both are gone -- applying only one of the two swaps prints 19-digit
  // garbage.)
  if (msg.size() < 8) {
    _impl->log(Severity::Error) << "Broker returned " << msg.size()
                                << " statistics counters, expected 8";
    return std::nullopt;
  }
  std::array<std::uint64_t, 8> counters{};
  for (size_t i = 0; i < 8; i++) {
    const size_t n = std::min(msg.at(i).size(), sizeof(uint64_t));
    std::memcpy(&counters[i], msg.at(i).data(), n);
  }
  return counters;
}

std::string const &Broker::settings_address() const {
  return _impl->settings_address;
}

std::string const &Broker::settings_ipc() const { return _impl->ipc.settings; }

void Broker::restart_fleet() {
  {
    std::lock_guard<std::mutex> lock(_impl->control_mutex);
    if (!_impl->running || !_impl->control_pub)
      return;
    // The same framing as the subscription table's messages (and as any
    // agent's JSON publish): topic, wire header, JSON body. Agents read
    // payload["cmd"] in Agent::remote_control().
    zmq::multipart_t out;
    out.addstr(CONTROL_TOPIC);
    out.addstr(Mads::detail::make_wire_header(
        WireFormat::Json, Mads::detail::Comp::None, false));
    out.addstr(Mads::detail::encode_payload(nlohmann::json{{"cmd", "restart"}},
                                            WireFormat::Json));
    out.send(_impl->control_pub);
  }
  if (paused())
    _impl->log(Severity::Warn) << timestamp()
                               << "Fleet restart queued: the broker is paused, "
                                  "agents get it on resume";
  else
    _impl->log(Severity::Ok) << timestamp()
                             << "Fleet restart sent to every remote-controlled "
                                "agent";
}

} // namespace Mads
