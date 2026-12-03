/*
  ____            _
 | __ ) _ __ ___ | | _____ _ __
 |  _ \| '__/ _ \| |/ / _ \ '__|
 | |_) | | | (_) |   <  __/ |
 |____/|_|  \___/|_|\_\___|_|
  ____            _
 |  _ \ _ __ ___ | |__   ___
 | |_) | '__/ _ \| '_ \ / _ \
 |  __/| | | (_) | |_) |  __/
 |_|   |_|  \___/|_.__/ \___|

Small, dependency-light readiness probes shared by `mads up`'s
`ready = "broker" | "port:<n>"` and (later, on a different branch) by
`mads doctor`'s broker-reachability check. Kept outside agent.hpp/.cpp on
purpose: neither probe needs a full Mads::Agent.

Author(s): Paolo Bosetti
*/
#ifndef MADS_BROKER_PROBE_HPP
#define MADS_BROKER_PROBE_HPP

#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <string>

namespace Mads {

/**
 * @brief Client-side CURVE credentials for a probe socket: the same
 * key_dir/client/server naming convention every mads-* executable's
 * --crypto/--keys_dir/--key_client/--key_broker flags configure (and that
 * Mads::CurveAuth::setup_curve_client() reads).
 *
 * Every probe below takes this as an optional: unset means "probe in the
 * clear", which is right only against a broker started without --crypto. A
 * CURVE-secured broker drops a plain peer during the ZMTP handshake, before
 * a single application frame is exchanged, so an unencrypted probe against
 * an encrypted broker cannot distinguish that broker from a dead one -- it
 * simply never gets an answer.
 */
struct ProbeCurveKeys {
  std::filesystem::path key_dir;
  std::string client_key_name = "client";
  std::string server_key_name = "broker";
};

/**
 * @brief Probes whether a MADS broker's settings endpoint is up and speaking
 * the MADS wire protocol: connects a REQ socket to `uri`, sends
 * `[Mads::version(), "settings", <probe-name>]` and waits up to `timeout` for any
 * reply. Any protocol-shaped reply counts as success -- this does not try to
 * load or validate settings for a real agent, it only proves the broker is
 * listening and answering. ZeroMQ's own TCP reconnect logic means a single
 * bounded receive is enough to also cover "not up yet" within `timeout`.
 *
 * @param uri broker settings endpoint, e.g. "tcp://localhost:9092".
 * @param timeout time budget to wait for a reachable broker.
 * @param curve CURVE credentials to probe with; must be set to reach a
 * broker running with --crypto, and must be unset to reach one without it.
 * @return true if the broker replied within timeout, false otherwise (never
 * throws -- unreadable key files are reported as "no reply").
 */
bool probe_broker(const std::string &uri, std::chrono::milliseconds timeout,
                  const std::optional<ProbeCurveKeys> &curve = std::nullopt);

/**
 * @brief Probes whether a local TCP port is accepting connections, retrying
 * (short bounded attempts) until `timeout` elapses. Used by
 * `ready = "port:<n>"`.
 *
 * @param host hostname or IP to probe; "localhost" and an empty string both
 * mean 127.0.0.1.
 * @param port TCP port number.
 * @param timeout time budget to wait for the port to start accepting.
 * @return true if a connection succeeded within timeout, false otherwise
 * (never throws).
 */
bool probe_tcp_port(const std::string &host, int port,
                    std::chrono::milliseconds timeout);

/// Outcome of a CURVE-handshake probe (ZMQ_DEVELOPMENT.md §2.1): what a
/// socket monitor actually observed, distinguishing "the broker rejected
/// this key" from "nothing answered at all" -- a rejection previously
/// surfaced as an identical bare timeout in both cases.
enum class CurveProbeResult { Connected, RejectedAuth, Timeout };

/**
 * @brief Attempts a real CURVE handshake against `uri`, using the client and
 * server keys Mads::CurveAuth::setup_curve_client() reads from `key_dir`
 * (same file convention as `mads doctor --crypto`'s key check). A
 * Mads::SocketMonitor attached before connecting distinguishes a genuine
 * ZMQ_EVENT_HANDSHAKE_FAILED_AUTH rejection from an unreachable broker or an
 * unresponsive one, both of which previously looked identical -- a timeout.
 *
 * @param uri broker endpoint to connect a CURVE client socket to (frontend,
 * backend, or settings -- any CURVE-secured socket works).
 * @param key_dir directory holding the client/server key files.
 * @param client_key_name base name of the client's key files.
 * @param server_key_name base name of the server's public key file.
 * @param timeout time budget to wait for the handshake to resolve.
 * @return the observed outcome; never throws (a key-loading failure or any
 * other exception is reported as Timeout).
 */
CurveProbeResult
probe_curve_handshake(const std::string &uri,
                      const std::filesystem::path &key_dir,
                      const std::string &client_key_name,
                      const std::string &server_key_name,
                      std::chrono::milliseconds timeout);

/**
 * @brief Reads one live subscription table off a broker that was started
 * with `[broker] subscription_table = true`, by subscribing to the
 * `:subscriptions` topic exactly as any ordinary agent would.
 *
 * The table is a topic -> live-subscriber-count map, built by the broker
 * from its XPUB backend's own subscribe/unsubscribe notifications. It is
 * deliberately *anonymous*: ZMQ subscription frames carry no peer identity,
 * so this says how many sockets are subscribed to a prefix, never which
 * agents they belong to. Keys are the prefixes actually passed to
 * `zmq_setsockopt(ZMQ_SUBSCRIBE)`, i.e. a declared `sub_topic` entry after
 * Mads::literal_prefix() -- a wildcard entry appears here as its literal
 * prefix, not as the pattern.
 *
 * The broker republishes the table about once a second, so `timeout` must
 * comfortably exceed that to be reliable; 2000 ms or more is sensible.
 *
 * @param sub_uri the broker's *backend* (subscribe) endpoint, i.e. where
 * agents connect their SUB sockets.
 * @param timeout how long to wait for one table to arrive.
 * @param curve CURVE credentials to subscribe with; must be set when the
 * broker runs with --crypto, exactly as for any other agent's SUB socket.
 * @return the decoded table, or nullopt if none arrived in time (broker
 * down, `subscription_table` not enabled, or the wrong encryption mode for
 * this broker). Never throws.
 */
std::optional<std::map<std::string, int>>
fetch_subscription_table(const std::string &sub_uri,
                         std::chrono::milliseconds timeout,
                         const std::optional<ProbeCurveKeys> &curve = std::nullopt);

/**
 * @brief Sends one command to the broker's settings endpoint, the way an
 * agent does (`[Mads::version(), command, "__mads_cli__"]` over REQ), and
 * returns the first frame of the reply.
 *
 * @param uri the broker's settings endpoint (tcp:// or ipc://).
 * @param command e.g. "transport" or Mads::Broker::RESTART_FLEET_CMD.
 * @param timeout time budget for the round trip.
 * @param curve CURVE credentials, needed exactly as for probe_broker().
 * @return the reply's first frame -- a broker that does not know `command`
 * answers with a bare Mads::version() -- or nullopt if nothing answered in
 * time. Never throws.
 */
std::optional<std::string>
broker_command(const std::string &uri, const std::string &command,
               std::chrono::milliseconds timeout,
               const std::optional<ProbeCurveKeys> &curve = std::nullopt);

/**
 * @brief Asks the broker's settings endpoint which local transports it
 * offers, with the same `transport` command an agent sends during startup
 * (see src/detail/transport.hpp for the request/reply contract).
 *
 * @param uri the broker's settings endpoint (tcp:// or ipc://).
 * @param timeout time budget for the round trip.
 * @param curve CURVE credentials, needed exactly as for probe_broker().
 * @return the reply's single frame -- a JSON object from a broker that knows
 * the command, an empty string from one that predates it -- or nullopt if
 * nothing answered in time. Never throws.
 */
std::optional<std::string>
fetch_broker_transport(const std::string &uri, std::chrono::milliseconds timeout,
                       const std::optional<ProbeCurveKeys> &curve = std::nullopt);

} // namespace Mads

#endif // MADS_BROKER_PROBE_HPP
