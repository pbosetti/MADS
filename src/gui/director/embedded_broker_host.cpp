#include "embedded_broker_host.hpp"

#include "../../detail/embedded_broker.hpp"

#include <algorithm>
#include <exception>

namespace {

constexpr std::size_t kMaxLogLines = 600;
constexpr std::size_t kRateHistorySamples = 120;

// ANSI colors, so the director's existing log renderer shows the severity.
const char* severity_color(Mads::Broker::Severity severity) {
  switch (severity) {
    case Mads::Broker::Severity::Ok:
      return "\x1b[32m";
    case Mads::Broker::Severity::Warn:
      return "\x1b[33m";
    case Mads::Broker::Severity::Error:
      return "\x1b[31m";
    default:
      return "";
  }
}

void push_rate(std::vector<float>* history, double value) {
  history->push_back(static_cast<float>(value));
  if (history->size() > kRateHistorySamples) {
    history->erase(history->begin());
  }
}

}  // namespace

EmbeddedBrokerHost::EmbeddedBrokerHost(Mads::EmbeddedBrokerConfig config, std::filesystem::path base_dir)
    : _config(std::move(config)), _base_dir(std::move(base_dir)) {}

EmbeddedBrokerHost::~EmbeddedBrokerHost() { stop(); }

Mads::Broker::Options EmbeddedBrokerHost::options() const {
  return Mads::embedded_broker_options(_config, _base_dir);
}

bool EmbeddedBrokerHost::start(std::string* out_error) {
  if (running()) {
    return true;
  }
  _broker.reset();
  _wanted = true;
  _last_error.clear();
  {
    std::lock_guard lock(_mutex);
    _endpoints.clear();
  }
  _rates = {};
  _last_counters = {};
  _last_sample = {};

  _broker = std::make_unique<Mads::Broker>(options());
  _broker->on_log = [this](Mads::Broker::Severity severity, const std::string& text) { log(severity, text); };
  _broker->on_endpoint = [this](const std::string& label, const std::string& value) {
    std::lock_guard lock(_mutex);
    const auto it = std::find_if(_endpoints.begin(), _endpoints.end(),
                                 [&](const auto& entry) { return entry.first == label; });
    if (it == _endpoints.end()) {
      _endpoints.emplace_back(label, value);
    } else {
      it->second = value;
    }
  };
  try {
    _broker->start();
  } catch (const std::exception& e) {
    _last_error = e.what();
    log(Mads::Broker::Severity::Error, std::string("Broker failed to start: ") + e.what());
    _broker.reset();
    if (out_error != nullptr) {
      *out_error = "Embedded broker failed to start: " + _last_error;
    }
    return false;
  }
  _started_at = std::chrono::steady_clock::now();
  return true;
}

void EmbeddedBrokerHost::stop() {
  _wanted = false;
  if (_broker) {
    _broker->stop();
    log(Mads::Broker::Severity::Info, "Broker stopped.");
  }
}

void EmbeddedBrokerHost::pause() {
  if (running()) _broker->pause();
}

void EmbeddedBrokerHost::resume() {
  if (running()) _broker->resume();
}

bool EmbeddedBrokerHost::restart_fleet() {
  if (!running()) return false;
  _broker->restart_fleet();
  return true;
}

void EmbeddedBrokerHost::tick(std::chrono::duration<double> period) {
  if (!running()) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (_last_sample != std::chrono::steady_clock::time_point{} && now - _last_sample < period) {
    return;
  }
  const auto counters = _broker->statistics();
  if (!counters.has_value()) {
    return;
  }
  if (_last_sample != std::chrono::steady_clock::time_point{}) {
    const double dt = std::chrono::duration<double>(now - _last_sample).count();
    // [0..3] frontend msgs/bytes in, msgs/bytes out; [4..7] the same, backend.
    const auto rate = [&](int i) { return static_cast<double>((*counters)[i] - _last_counters[i]) / dt; };
    push_rate(&_rates.msgs_in, rate(0));
    push_rate(&_rates.bytes_in, rate(1));
    push_rate(&_rates.msgs_out, rate(6));
    push_rate(&_rates.bytes_out, rate(7));
  }
  _last_counters = *counters;
  _last_sample = now;
}

std::deque<std::string> EmbeddedBrokerHost::logs() const {
  std::lock_guard lock(_mutex);
  return _logs;
}

std::vector<std::pair<std::string, std::string>> EmbeddedBrokerHost::endpoints() const {
  std::lock_guard lock(_mutex);
  return _endpoints;
}

void EmbeddedBrokerHost::log(Mads::Broker::Severity severity, const std::string& text) {
  const char* color = severity_color(severity);
  std::lock_guard lock(_mutex);
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t end = std::min(text.find('\n', start), text.size());
    _logs.push_back(std::string(color) + text.substr(start, end - start) + (*color ? "\x1b[0m" : ""));
    start = end + 1;
  }
  while (_logs.size() > kMaxLogLines) {
    _logs.pop_front();
  }
}
