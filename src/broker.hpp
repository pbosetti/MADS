/*
  ____            _
 | __ ) _ __ ___ | | _____ _ __
 |  _ \| '__/ _ \| |/ / _ \ '__|
 | |_) | | | (_) |   <  __/ |
 |____/|_|  \___/|_|\_\___|_|

An embeddable MADS broker: everything `mads-broker` does except its terminal
user interface (the dashboard, the keys, signal handling, daemon prints),
which stays in src/main/broker.cpp.

  Mads::Broker::Options opts;
  opts.settings_path = "mads.ini";
  Mads::Broker broker(opts);
  broker.on_log = [](Mads::Broker::Severity, std::string const &line) {...};
  broker.start();   // binds, starts its threads, returns
  ...
  broker.stop();    // or just let the destructor do it

Author(s): Paolo Bosetti
*/
#ifndef MADS_BROKER_HPP
#define MADS_BROKER_HPP

#include "mads.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace Mads {

/**
 * @brief The MADS broker: XSUB/XPUB proxy, settings service (ROUTER plus a
 * worker pool), optional ipc endpoints, CURVE, remote settings editing, UDP
 * service discovery and the settings-file watcher, behind one object.
 *
 * A Broker is started once: start() after stop() is not supported. It owns
 * its own ZeroMQ context, so several brokers (on different ports) can live
 * in one process. Note that start() applies `[broker] max_open_files` to the
 * whole process (see detail/fd_limit.hpp).
 */
class Broker {
public:
  enum class Severity { Info, Ok, Warn, Error };

  struct Options {
    /// Settings file (TOML) the broker reads and serves to agents.
    std::string settings_path = SETTINGS_PATH;
    /// Section of the settings file with the broker's own keys.
    std::string section = "broker";
    /// Service-discovery room.
    std::string room = MADS_SERVICE_ROOM;
    /// CURVE: name of the broker keypair (`<name>.key|.pub` in keys_dir);
    /// empty for plain tcp.
    std::string crypto_key;
    /// Directory with the CURVE keypairs; empty means `<prefix>/etc`.
    std::filesystem::path keys_dir;
    /// When UDP advertising cannot start (e.g. the network is not up yet
    /// during boot), keep retrying every 5 s instead of giving up.
    bool retry_discovery = false;
  };

  /// Log sink, called from any of the broker's threads with one message
  /// (possibly several lines, no trailing newline). Unset: Info/Ok go to
  /// std::cout, Warn/Error to std::cerr. Set it before start().
  std::function<void(Severity, std::string const &)> on_log;
  /// Called with a (label, value) pair describing the broker's setup
  /// ("Frontend (XSUB)", "tcp://*:9090"), once per label and again when a
  /// value changes. Optional; set it before start().
  std::function<void(std::string const &, std::string const &)> on_endpoint;

  explicit Broker(Options options);
  ~Broker(); ///< stop()
  Broker(Broker const &) = delete;
  Broker &operator=(Broker const &) = delete;

  /// Reads the settings, binds every endpoint and starts the broker's
  /// threads, then returns. Throws std::runtime_error on a fatal setup
  /// error, after undoing whatever it had set up.
  void start();
  /// Orderly shutdown: joins every thread, closes the context and removes
  /// the ipc socket files. Idempotent.
  void stop();
  /// True from a successful start() until stop() or a fatal error in a
  /// settings worker (which is logged); poll it to notice the latter.
  bool running() const;

  /// Stops/restarts forwarding messages (the steerable proxy's PAUSE and
  /// RESUME). No-ops when the broker is not running.
  void pause();
  void resume();
  bool paused() const;
  /// Publishes {"cmd": "restart"} on CONTROL_TOPIC, so that every agent with
  /// remote control enabled restarts (and fetches its settings again). While
  /// paused, the message is delivered on resume(). No-op when not running.
  void restart_fleet();
  /// Settings-port command that makes the broker call restart_fleet():
  /// a REQ sending [version, RESTART_FLEET_CMD, name] gets back "ok". This
  /// is how a broker running as a service is asked from outside
  /// (`mads-broker --restart-fleet`), on any OS.
  static constexpr const char *RESTART_FLEET_CMD = "restart_fleet";

  /// The 8 counters of zmq_proxy_steerable(): frontend messages in, bytes
  /// in, messages out, bytes out, then the same for the backend. nullopt
  /// when the broker is not running or the reply is malformed.
  std::optional<std::array<std::uint64_t, 8>> statistics();

  /// The settings endpoint as configured (e.g. "tcp://*:9092"); valid after
  /// start().
  std::string const &settings_address() const;
  /// The ipc settings endpoint actually bound, or empty; valid after start().
  std::string const &settings_ipc() const;

private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

} // namespace Mads

#endif // MADS_BROKER_HPP
