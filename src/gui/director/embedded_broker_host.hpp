#pragma once

// The director's in-process broker: a Mads::Broker built from director.toml's
// `[broker]` section without `command`, plus what the GUI panel shows of it
// (log, endpoints, traffic rates). Mads::Broker cannot start again after
// stop(), so every (re)start builds a new one.

#include "../../broker.hpp"
#include "../../detail/director_config.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class EmbeddedBrokerHost {
 public:
  EmbeddedBrokerHost(Mads::EmbeddedBrokerConfig config, std::filesystem::path base_dir);
  ~EmbeddedBrokerHost();
  EmbeddedBrokerHost(const EmbeddedBrokerHost&) = delete;
  EmbeddedBrokerHost& operator=(const EmbeddedBrokerHost&) = delete;

  bool start(std::string* out_error);
  void stop();
  bool restart(std::string* out_error) {
    stop();
    return start(out_error);
  }
  bool running() const { return _broker && _broker->running(); }
  /// True once start() was called and until stop(): the user wants it up.
  bool wanted() const { return _wanted; }
  void pause();
  void resume();
  bool paused() const { return running() && _broker->paused(); }
  bool restart_fleet();

  /// The options it runs with; set_config() takes effect on the next start.
  const Mads::EmbeddedBrokerConfig& config() const { return _config; }
  void set_config(Mads::EmbeddedBrokerConfig config) { _config = std::move(config); }
  const std::filesystem::path& base_dir() const { return _base_dir; }
  /// What the current config resolves to (settings file, section, ...).
  Mads::Broker::Options options() const;

  /// Samples traffic counters every `period`; call once per frame.
  void tick(std::chrono::duration<double> period);

  std::chrono::steady_clock::time_point started_at() const { return _started_at; }
  const std::string& last_error() const { return _last_error; }

  struct Rates {
    std::vector<float> msgs_in, msgs_out, bytes_in, bytes_out; // per second
  };
  const Rates& rates() const { return _rates; }
  /// Snapshot copies: the broker's threads write these.
  std::deque<std::string> logs() const;
  std::vector<std::pair<std::string, std::string>> endpoints() const;

 private:
  void log(Mads::Broker::Severity severity, const std::string& text);

  Mads::EmbeddedBrokerConfig _config;
  std::filesystem::path _base_dir;
  std::unique_ptr<Mads::Broker> _broker;
  bool _wanted = false;
  std::string _last_error;
  std::chrono::steady_clock::time_point _started_at{};

  mutable std::mutex _mutex; // guards _logs and _endpoints
  std::deque<std::string> _logs;
  std::vector<std::pair<std::string, std::string>> _endpoints;

  Rates _rates;
  std::array<std::uint64_t, 8> _last_counters{};
  std::chrono::steady_clock::time_point _last_sample{};
};
