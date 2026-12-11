/*
Turns a director.toml `[broker]` section without `command`
(Mads::EmbeddedBrokerConfig) into the Mads::Broker::Options that `mads up` and
`mads-director` start their embedded broker with, and back into TOML text.

Author(s): Paolo Bosetti
*/
#ifndef MADS_DETAIL_EMBEDDED_BROKER_HPP
#define MADS_DETAIL_EMBEDDED_BROKER_HPP

#include "../broker.hpp"
#include "../exec_path.hpp"
#include "director_config.hpp"

#include <filesystem>
#include <sstream>
#include <string>

namespace Mads {

/**
 * @brief Broker options for an embedded broker. Relative `settings` and
 * `keys_dir` resolve against `base_dir` (the director.toml directory). With
 * no `settings`, `<base_dir>/mads.ini` is used when it exists, else
 * `<prefix>/etc/mads.ini` -- the same fallback as `mads-broker`.
 */
inline Broker::Options embedded_broker_options(EmbeddedBrokerConfig const &cfg,
                                               std::filesystem::path const &base_dir) {
  namespace fs = std::filesystem;
  Broker::Options opts;
  if (!cfg.settings.empty()) {
    opts.settings_path = (base_dir / cfg.settings).string();
  } else {
    std::error_code ec;
    const fs::path local = base_dir / SETTINGS_PATH;
    opts.settings_path = fs::exists(local, ec)
                             ? local.string()
                             : exec_dir("../etc/" SETTINGS_PATH);
  }
  if (!cfg.section.empty()) opts.section = cfg.section;
  if (!cfg.room.empty()) opts.room = cfg.room;
  opts.crypto_key = cfg.crypto;
  if (!cfg.keys_dir.empty()) opts.keys_dir = base_dir / cfg.keys_dir;
  opts.retry_discovery = cfg.retry_discovery;
  return opts;
}

/// The `[broker]` section that reproduces `cfg` (only non-default keys).
inline std::string embedded_broker_toml(EmbeddedBrokerConfig const &cfg) {
  std::ostringstream out;
  out << "[broker] # no 'command': mads-director/mads up run the broker "
         "themselves\n";
  const auto quoted = [&](char const *key, std::string const &value) {
    if (value.empty()) return;
    out << key << " = \"";
    for (char c : value) {
      if (c == '"' || c == '\\') out << '\\';
      out << c;
    }
    out << "\"\n";
  };
  quoted("settings", cfg.settings);
  quoted("section", cfg.section);
  quoted("room", cfg.room);
  quoted("crypto", cfg.crypto);
  quoted("keys_dir", cfg.keys_dir);
  if (cfg.retry_discovery) out << "retry_discovery = true\n";
  return out.str();
}

} // namespace Mads

#endif // MADS_DETAIL_EMBEDDED_BROKER_HPP
