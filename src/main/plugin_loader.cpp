/*
  ____  _             _         _                 _
 |  _ \| |_   _  __ _(_)_ __   | | ___   __ _  __| | ___ _ __
 | |_) | | | | |/ _` | | '_ \  | |/ _ \ / _` |/ _` |/ _ \ '__|
 |  __/| | |_| | (_| | | | | | | | (_) | (_| | (_| |  __/ |
 |_|   |_|\__,_|\__, |_|_| |_| |_|\___/ \__,_|\__,_|\___|_|
                |___/

This is a plugin-based general purpose filter for the Mads framework.
Actual work is done by the plugins, this executable is just a wrapper.
Author(s): Paolo Bosetti
*/
#include "../agent_app.hpp"
#include "../detail/plugin_protocol.hpp"
#include "../detail/transport.hpp"
#include "../exec_path.hpp"
#include "../mads.hpp"
#include <cxxopts.hpp>
#include <filesystem>
#include <memory>
#include <pugg/Kernel.h>
#include <regex>

#if defined(PLUGIN_LOADER_SOURCE)
#include <chrono>
#include <source.hpp>
#define PLUGIN_CLASS Source
#define PLUGIN_NAME "Source"
#define PLUGIN_DEFAULT "publish.plugin"
#define AGENT_NAME_DEFAULT "publish"
#elif defined(PLUGIN_LOADER_FILTER)
#include <filter.hpp>
#define PLUGIN_CLASS Filter
#define PLUGIN_NAME "Filter"
#ifdef PLUGIN_LOADER_LOGGER
// mads-logger: deprecated shortcut for `mads filter mongodb.plugin -n logger -b`
#define PLUGIN_DEFAULT "mongodb.plugin"
#define AGENT_NAME_DEFAULT "logger"
#else
#define PLUGIN_DEFAULT "bridge.plugin"
#define AGENT_NAME_DEFAULT "bridge"
#endif
#elif defined(PLUGIN_LOADER_SINK)
#include <sink.hpp>
#define PLUGIN_CLASS Sink
#define PLUGIN_NAME "Sink"
#define PLUGIN_DEFAULT "feedback.plugin"
#define AGENT_NAME_DEFAULT "feedback"
#else
#error "No plugin type defined"
#endif

#define MADS_PLUGIN_MIN_PROTOCOL 7

// Plugin protocol V9 adds the shared-memory blob hooks (read-only input views
// and host-provided output buffers, see the agent's shared-memory data
// plane); older mads_plugin headers lack them.
#if PLUGIN_PROTOCOL_VERSION >= 9
#define MADS_PLUGIN_SHM 1
#else
#define MADS_PLUGIN_SHM 0
#endif

using namespace std;
using namespace cxxopts;
using namespace Mads;
using json = nlohmann::json;
namespace fs = std::filesystem;

#if defined(PLUGIN_LOADER_SOURCE)
using Plugin = Source<json>;
using PluginDriver = SourceDriver<json>;
#elif defined(PLUGIN_LOADER_FILTER)
using Plugin = Filter<json, json>;
using PluginDriver = FilterDriver<json, json>;
#elif defined(PLUGIN_LOADER_SINK)
using Plugin = Sink<json>;
using PluginDriver = SinkDriver<json>;
#endif

#include <cctype>
#include <locale>
#include <nlohmann/json.hpp>
#include <string>

using namespace std;
using json = nlohmann::json;

#if MADS_PLUGIN_SHM
// Owns a ring slot acquired for a plugin's shared output during one loop
// iteration, and gives it back if the iteration ends without publishing it
// (publish_slot() consumes the slot, so this is then a no-op). The BlobBuffer
// contract says the plugin writes nothing when it reports no blob
// (size == 0) or an overflow (size > capacity): the slot is then abandoned,
// which keeps the payload previously published in it valid. A blob that was
// written but not published (error return, torn input) is discarded.
struct SlotGuard {
  Agent &agent;
  WritableSlot slot{};
  bool written = false;
  void release() {
    if (!slot)
      return;
    if (written)
      agent.discard_slot(slot);
    else
      agent.abandon_slot(slot);
  }
  ~SlotGuard() { release(); }
};
#endif

json str_to_num(const string &s) {
  string str = s;

  // Trim leading/trailing whitespace
  auto ltrim = [](string &s) {
    s.erase(s.begin(), find_if(s.begin(), s.end(),
                               [](unsigned char ch) { return !isspace(ch); }));
  };
  auto rtrim = [](string &s) {
    s.erase(find_if(s.rbegin(), s.rend(),
                    [](unsigned char ch) { return !isspace(ch); })
                .base(),
            s.end());
  };
  ltrim(str);
  rtrim(str);

  // Try bool
  if (str == "true" || str == "TRUE")
    return true;
  else if (str == "false" || str == "FALSE")
    return false;

  // Try integer
  try {
    size_t pos;
    long long val = std::stoll(str, &pos);
    if (pos == str.size()) {
      return val; // fully parsed as int
    }
  } catch (...) {
    // ignore
  }

  // Try float/double
  try {
    size_t pos;
    double val = std::stod(str, &pos);
    if (pos == str.size()) {
      return val; // fully parsed as float
    }
  } catch (...) {
    // ignore
  }

  // Fallback: return string
  return str;
}

int main(int argc, char *argv[]) {
  string plugin_name, plugin_file = PLUGIN_DEFAULT,
                      agent_name = AGENT_NAME_DEFAULT;
  size_t count = 0, count_err = 0;
  size_t delay = 0;
  bool silent = false;

  // CLI options
  AgentApp agent(argv[0], SETTINGS_URI);
  // clang-format off
  agent.options()
    ("plugin", "Plugin to load", value<string>())
    ("driver", "Driver to instantiate from the plugin file (default: the 'driver' setting, else the file stem)", value<string>())
    ("n,name", "Agent name (default to plugin name)", value<string>())
    ("i,agent-id", "Agent ID to be added to JSON frames", value<string>())
    ("d,delay", "Initial delay before forst message in ms (default 0)", value<size_t>())
    ("o,option", "Additional plugin options (may be repeated)", value<vector<string>>())
    ("silent", "Silent mode (don't print status line)");
  #if defined(PLUGIN_LOADER_SOURCE) or defined(PLUGIN_LOADER_FILTER)
  agent.options()
    ("p,period", "Sampling period (default 100 ms)", value<size_t>());
  #endif
  #if defined(PLUGIN_LOADER_FILTER) || defined(PLUGIN_LOADER_SINK)
  agent.options()
    ("b,dont-block", "don't block on read");
  #endif
  // clang-format on
  agent.add_common_options();

  agent.raw_options().parse_positional({"plugin"});
  agent.raw_options().positional_help("<name.plugin>");
  auto options_parsed = agent.parse_options(argc, argv);
  if (int rc = AgentApp::handle_standard_exit_options<AgentApp>(
          options_parsed, agent.raw_options(), argv);
      rc >= 0) {
    return rc;
  }

  if (options_parsed.count("plugin") != 0) {
    plugin_file = options_parsed["plugin"].as<string>();
    if (!plugin_file.ends_with(".plugin")) {
      plugin_file += ".plugin";
    }
    agent_name = fs::path(plugin_file).stem().string();
  }
  if (options_parsed.count("name") != 0) {
    agent_name = options_parsed["name"].as<string>();
  }
  if (options_parsed.count("delay") != 0) {
    delay = options_parsed["delay"].as<size_t>();
  }

  if (options_parsed.count("silent") != 0) {
    silent = true;
  }

  // Settings section is fixed by CLI precedence (-n/--name, else the
  // --plugin stem, else the compiled-in default) resolved above -- it has to
  // be known before we can ask the broker for anything, including a plugin
  // served as an attachment. fetch_settings() only fetches (settings +
  // attachment); it does not bind the section or start the loop watchdog,
  // so it is safe to call before the plugin exists. init() (below) reuses
  // what it fetched and completes the rest.
  agent.set_agent_name(agent_name);
  try {
    agent.fetch_settings(options_parsed);
  } catch (const AgentError &e) {
    cerr << fg::red << "Error fetching settings: " << e.what() << fg::reset
         << endl;
    exit(EXIT_FAILURE);
  } catch (const std::exception &e) {
    cerr << fg::red << "Runtime error fetching settings: " << e.what()
         << fg::reset << endl;
    exit(EXIT_FAILURE);
  }
  json settings = agent.settings_json();

  // File: --plugin > attachment (broker-served OTA) > compiled-in default.
  if (options_parsed.count("plugin") == 0 && !agent.attachment_path().empty()) {
    plugin_file = agent.attachment_path().string();
  }
  if (!fs::exists(plugin_file)) {
    cerr << style::italic
         << "  Searching for installed plugin in the default location "
         << style::reset;
#ifdef _WIN32
    cerr << Mads::exec_dir("../bin/") << endl;
    plugin_file = Mads::exec_dir("../bin/" + plugin_file);
#else
    cerr << Mads::exec_dir("../lib/") << endl;
    plugin_file = Mads::exec_dir("../lib/" + plugin_file);
#endif
  }
  if (!fs::exists(plugin_file)) {
    cerr << fg::red << "Error: cannot find plugin file " << plugin_file
         << " (extension .plugin is required!)" << fg::reset << endl;
#ifdef PLUGIN_LOADER_LOGGER
    cerr << fg::yellow
         << "mads logger needs the MongoDB plugin, which is not installed: "
            "install it with `mads package -i mongodb.plugin`"
         << fg::reset << endl;
#endif
    exit(1);
  }
#ifdef PLUGIN_LOADER_LOGGER
  cerr << fg::yellow
       << "Warning: `mads logger` is deprecated, it is just a shortcut for "
          "`mads filter mongodb.plugin -n logger -b`"
       << fg::reset << endl;
#endif

  // Driver: --driver > 'driver' setting > file stem.
  plugin_name = fs::path(plugin_file).stem().string();
  string driver_source = "file stem";
  if (settings.contains("driver") && settings["driver"].is_string()) {
    plugin_name = settings["driver"].get<string>();
    driver_source = "'driver' setting";
  }
  if (options_parsed.count("driver") != 0) {
    plugin_name = options_parsed["driver"].as<string>();
    driver_source = "--driver";
  }

  pugg::Kernel kernel;
  kernel.add_server<PLUGIN_CLASS<>>();
  if (!kernel.load_plugin(plugin_file)) {
    // last_error() names e.g. a protocol mismatch (a plugin built against
    // older mads_plugin headers than this host's).
    cerr << fg::red << "Error: cannot load plugin file " << plugin_file << ": "
         << kernel.last_error() << fg::reset << endl;
    exit(1);
  }
  PluginDriver *plugin_driver =
      kernel.get_driver<PluginDriver>(Plugin::server_name(), plugin_name);
  if (plugin_driver == nullptr) {
    cerr << fg::red << "Error: cannot find plugin driver " << plugin_name
         << " (from " << driver_source << ") in plugin at " << plugin_file
         << fg::reset << endl;
    auto drivers = kernel.get_all_drivers<PluginDriver>(Plugin::server_name());
    cerr << "Available drivers (run `mads inspect_plugin <path>` for more):"
         << endl;
    for (auto &d : drivers) {
      cerr << "- " << d->name() << endl;
    }
    exit(1);
  }
  // pugg rejects drivers older than this host's protocol, but not newer
  // ones, whose vtables do not match ours: check before instantiating.
  if (auto why = detail::plugin_protocol_mismatch(plugin_driver->version(),
                                                  PLUGIN_PROTOCOL_VERSION,
                                                  PLUGIN_PROTOCOL_VERSION);
      !why.empty()) {
    cerr << style::bold << fg::red << "Fatal error: cannot load "
         << plugin_file << ": " << why << fg::reset << style::reset << endl;
    return EXIT_FAILURE;
  }
  // Create the class from the plugin:
  auto plugin = std::unique_ptr<Plugin>(plugin_driver->create());

  cerr << style::bold << "Plugin settings:" << style::reset << endl
       << "  Plugin:           " << style::bold << plugin_file
       << " (loaded as " << agent_name << "/" << plugin_name
       << " prot. v" << plugin->version << ")" << style::reset << endl;

  if (plugin->version < MADS_PLUGIN_MIN_PROTOCOL) {
    cerr << style::bold << fg::red
         << "Fatal error: unsupported plugin protocol version. Minimum is "
         << plugin->version << ", loaded plugin protocol is version "
         << MADS_PLUGIN_MIN_PROTOCOL << ".\n"
         << "Recompile the plugin (see https://github.com/pbosetti/mads_plugin)"
         << fg::reset << style::reset << endl;
    return EXIT_FAILURE;
  }

  // kind() is a self-reported consistency check now, not a selector: the
  // settings section (agent_name) was already fixed above, since it drove
  // fetch_settings()/attachment/driver resolution. A well-formed plugin's
  // kind() matches the driver name it was loaded under (both come from the
  // same PLUGIN_NAME at registration); flag it if they disagree.
  if (plugin->kind() != plugin_name) {
    cerr << fg::yellow << "Warning: plugin kind '" << plugin->kind()
         << "' differs from the driver name '" << plugin_name
         << "' it was loaded under" << fg::reset << endl;
  }

  try {
    agent.init(options_parsed);
  } catch (const AgentError &e) {
    cerr << fg::red << "Error initializing agent: " << e.what() << fg::reset
         << endl;
    exit(EXIT_FAILURE);
  } catch (const std::exception &e) {
    cerr << fg::red << "Runtime error initializing agent: " << e.what()
         << fg::reset << endl;
    exit(EXIT_FAILURE);
  }
  #if defined(PLUGIN_LOADER_SINK) or defined(PLUGIN_LOADER_FILTER)
  agent.enable_remote_control();
  #else
  agent.enable_threaded_remote_control();
  #endif

  // Copy agent settings as plugin parameters
  settings = agent.settings_json();
  settings["agent_name"] = agent_name;
  if (options_parsed.count("agent-id")) {
    settings["agent_id"] = options_parsed["agent-id"].as<string>();
  }
  settings["prefix"] = Mads::prefix();
  // settings override: -o <key>=<value> patches the plugin-facing settings.
  if (options_parsed.count("option")) {
    auto re = regex(R"((.+?)=(.*))");
    smatch match;
    for (auto &v : options_parsed["option"].as<vector<string>>()) {
      if (regex_match(v, match, re)) {
        settings[match[1].str()] = str_to_num(match[2].str());
      }
    }
  }
  // Re-apply core agent settings that init() already consumed into member
  // variables, so that -o <key>=<value> overrides them too (not just plugin
  // params). Mirrors the string->enum mapping used in Agent::init().
  if (settings["receive_timeout"].is_number()) {
    agent.set_receive_timeout(settings["receive_timeout"].get<int>());
  }
  if (settings["wire_format"].is_string()) {
    string wf = settings["wire_format"].get<string>();
    agent.set_wire_format((wf == "msgpack" || wf == "MsgPack")
                              ? WireFormat::MsgPack
                              : WireFormat::Json);
  }
  if (settings["compression"].is_string()) {
    string comp = settings["compression"].get<string>();
    if (comp == "none")
      agent.set_compression(Compression::None);
    else if (comp == "snappy")
      agent.set_compression(Compression::Snappy);
    else
      agent.set_compression(Compression::Auto);
  }
  // deprecated queue size option:
  if (!settings["high_watermark"].is_null()) {
    agent.set_high_watermark(settings.value("high_watermark", 1000));
  }
  // init() already honoured `shm = true` in the settings; this makes
  // -o shm=true work too.
  if (settings.contains("shm") && settings["shm"].is_boolean() &&
      settings["shm"].get<bool>() && !agent.shared_output_enabled()) {
    // Same rules as init(); -o values arrive as JSON, so check their type.
    auto integer = [&](const char *key, int64_t def) -> int64_t {
      if (!settings.contains(key))
        return def;
      const json &v = settings[key];
      if (!v.is_number_integer() ||
          (v.is_number_unsigned() &&
           v.get<uint64_t>() >
               static_cast<uint64_t>((numeric_limits<int64_t>::max)())))
        throw AgentError(string(key) + " must be an integer, got " +
                         v.dump());
      return v.get<int64_t>();
    };
    try {
      string error;
      auto geometry = detail::shm_geometry(
          integer("shm_slots", detail::SHM_SLOTS_DEFAULT),
          integer("shm_slot_size", detail::SHM_SLOT_SIZE_DEFAULT), &error);
      if (!geometry)
        throw AgentError("Invalid shared-memory geometry: " + error);
      agent.enable_shared_output(geometry->slots, geometry->slot_size);
    } catch (const AgentError &e) {
      cerr << fg::red << "Error enabling shared memory: " << e.what()
           << fg::reset << endl;
      exit(EXIT_FAILURE);
    }
  }

#if defined(PLUGIN_LOADER_SOURCE) or defined(PLUGIN_LOADER_FILTER)
  chrono::milliseconds time{0};
  cerr << "  Sampling period:  " << style::bold;
  if (options_parsed.count("p") != 0) {
    time = chrono::milliseconds(options_parsed["p"].as<size_t>());
    cerr << fg::yellow << time.count() << " ms"
         << " (from -p option)" << fg::reset << style::reset << endl;
  } else if (!settings["period"].is_null()) {
    time = chrono::milliseconds(settings["period"].get<size_t>());
    cerr << time.count() << " ms"
         << " (from settings)" << style::reset << endl;
  } else {
    cerr << fg::red << "free run" << fg::reset << style::reset << " (default)"
         << endl;
  }
#endif

  agent.info(cerr);
  if (!settings["high_watermark"].is_null()) {
    cerr << fg::yellow 
         << "Warning: high_watermark setting is deprecated, use queue_size" 
         << fg::reset << endl;
  }
  agent.connect();

#if defined(PLUGIN_LOADER_FILTER) || defined(PLUGIN_LOADER_SINK)
  bool dont_block = settings.value("dont-block", false);
  dont_block = settings.value("dont_block", dont_block);
  if (!settings["dont-block"].is_null()) {
    cerr << fg::yellow
        << "Warning: dont-block setting is deprecated, use dont_block"
        << fg::reset << endl;
  }
  if (options_parsed.count("dont-block") != 0) {
    dont_block = true;
  }
#ifdef PLUGIN_LOADER_LOGGER
  // mongodb.plugin publishes its status from idle passes
  if (settings["dont_block"].is_null() && settings["dont-block"].is_null())
    dont_block = true;
#endif
  settings["dont_block"] = dont_block; // the effective mode, for the plugin
  if (dont_block) {
    cerr << fg::yellow << "Running in non-blocking mode" << fg::reset << endl;
  }

#endif

  plugin->set_params(settings);
  for (auto &[k, v] : plugin->info()) {
    cerr << "  " << left << setw(18) << k << style::bold << v << style::reset
         << endl;
  }
#if defined(PLUGIN_LOADER_SOURCE)
// TODO: in a forthcoming plugin protocol version, add blob_format to 
// FILTERS too, and adapt the agent_loop for filters accordingly
  string out_format = plugin->blob_format();
  cerr << "  Blob format:      " << style::bold << out_format << style::reset
       << endl;
#endif
#if MADS_PLUGIN_SHM
#if defined(PLUGIN_LOADER_SOURCE) || defined(PLUGIN_LOADER_FILTER)
  // Queried once, after set_params(): the plugin writes its blob straight
  // into a ring slot only if it supports it and the agent publishes through
  // shared memory.
  const bool shared_out =
      plugin->supports_shared_output() && agent.shared_output_enabled();
  cerr << "  Shared output:    " << style::bold
       << (shared_out ? "zero-copy (plugin writes into the ring)"
           : agent.shared_output_enabled() ? "copied into the ring"
                                           : "off")
       << style::reset << endl;
#endif
#if defined(PLUGIN_LOADER_FILTER) || defined(PLUGIN_LOADER_SINK)
  // Shared-memory input reaches the plugin as a read-only view
  // (load_data_view(), which by default copies and calls load_data()).
  agent.accept_shared_views(true);
#endif
#endif

  // Initial delay
  if (delay > 0) {
    this_thread::sleep_for(chrono::milliseconds(delay));
  }

  // Main loop
  agent.register_event(event_type::startup, settings, "modified_settings");
  cerr << fg::green << PLUGIN_NAME " plugin started" << fg::reset << endl;

#if defined(PLUGIN_LOADER_SOURCE)
  json out, err;
  return_type rt;
  vector<unsigned char> blob;
  agent.loop([&]() -> chrono::milliseconds {
    out.clear();
    blob.clear();
#if MADS_PLUGIN_SHM
    SlotGuard guard{agent};
    size_t slot_bytes = 0; // > 0: the blob is in guard.slot
    if (shared_out) {
      guard.slot = agent.acquire_slot();
      BlobBuffer buf{guard.slot.data, guard.slot.capacity, 0};
      rt = plugin->get_output_shared(out, buf);
      if (buf.size > buf.capacity) {
        // Overflow, whatever the return code: the plugin kept its data, so
        // fetch the same payload through the copying path.
        guard.release();
        out.clear();
        rt = plugin->get_output(out, &blob);
      } else {
        slot_bytes = buf.size; // 0: no blob, the guard gives the slot back
        guard.written = slot_bytes > 0;
      }
    } else {
      rt = plugin->get_output(out, &blob);
    }
#else
    rt = plugin->get_output(out, &blob);
#endif
    switch (rt) {
    case return_type::warning:
      try {
        out["warning"] = {{"get_output", plugin->error()}};
      } catch (...) {
        cerr << fg::yellow << "Warning getting data: " << plugin->error()
              << " (could not add to output JSON)" << fg::reset << endl;
      }
      [[fallthrough]];
    case return_type::success:
      if (out.empty()) {
        out["warning"]["get_output"] = "Plugin did not return any output";
      }
#if MADS_PLUGIN_SHM
      if (slot_bytes > 0) {
        if (!out.contains("format"))
          out["format"] = out_format;
        auto out_topic = out.value("topic", "");
        agent.publish_slot(guard.slot, slot_bytes, std::move(out), out_topic);
        break;
      }
#endif
      if (blob.size() > 0) {
        if (!out.contains("format"))
          out["format"] = out_format;
        auto out_topic = out.value("topic", "");
        agent.publish(blob, std::move(out), out_topic);
      } else if (!out.empty()) {
        auto out_topic = out.value("topic", "");
        agent.publish(std::move(out), out_topic);
      }
      break;
    case return_type::retry:
      return 0ms;
    case return_type::error:
      err = {{"error", {"get_output", plugin->error()}}};
      agent.register_event(event_type::message, err);
      count_err++;
      break;
    case return_type::critical:
      // cerr << fg::red << "Critical error getting data: " << plugin->error()
      //      << fg::reset << endl;
      count_err++;
      agent.runtime()->stop();
      throw std::runtime_error(string("Critical error in getting data: ") + plugin->error());
    }
    if (!silent) {
      cerr << "\r\x1b[0KMessages processed: " << fg::green << ++count
            << fg::reset << " total, " << fg::red << count_err << fg::reset
            << " with errors ";
      cerr.flush();
    }
    return plugin->next_loop_duration;
  }, time);

#elif defined(PLUGIN_LOADER_FILTER)
  json in, out = {}, err;
  return_type rt;
  message_type type;
  tuple<string, string, vector<unsigned char>> msg_blob;
  vector<unsigned char> blob{};
#if MADS_PLUGIN_SHM
  // The last shared-memory input: kept (with its mapping) until the next
  // message, so the view handed to load_data_view() stays readable through
  // the following process()/process_shared().
  SharedView view;
#endif
  agent.loop([&]() -> chrono::milliseconds {
    type = message_type::none;
    in.clear();
    out.clear();
    err.clear();
    blob.clear();
#if MADS_PLUGIN_SHM
    SlotGuard guard{agent};
    size_t slot_bytes = 0;    // > 0: the output blob is in guard.slot
    bool view_loaded = false; // this iteration loaded `view`
#endif
    try {
      type = agent.receive(dont_block);
    } catch (const AgentError &e) {
      cerr << fg::red << "Error receiving message: " << e.what()
            << fg::reset << endl;
    }
    // Topic of the message just received, whatever its type (json, blob or
    // shared): last_topic() tracks them all.
    const string topic =
        type == message_type::none ? string() : agent.last_topic();
    if (type != message_type::none && topic == agent.pub_topic()) {
      cerr << fg::yellow << "Warning: received message on the same topic (even partial) as the plugin published to, skipping to avoid loops" << fg::reset << endl;
      return 0ms; // dont use my own messages
    }
    // loading data into plugin
    if (type == message_type::json) {
      // agent.remote_control();
      if (topic == CONTROL_TOPIC) {
        return 0ms; // Control message, already handled
      }
      // Object fast path: avoids the agent re-dumping (MsgPack) and a second
      // parse here. Parsing happens at most once, inside last_json().
      try {
        in = get<1>(agent.last_json());
      } catch (json::parse_error &e) {
        cerr << fg::red << e.what() << endl
             <<"Error parsing message content:" << fg::reset
             << endl << get<1>(agent.last_message()) << endl;
        return 0ms;
      }
#if MADS_PLUGIN_SHM
      view = SharedView{};
#endif
      rt = plugin->load_data(in, topic);
    } else if (type == message_type::blob) {
#if MADS_PLUGIN_SHM
      view = SharedView{};
#endif
      msg_blob = agent.last_blob();
      in = json::parse(get<1>(msg_blob));
      rt = plugin->load_data(in, topic, &get<2>(msg_blob));
#if MADS_PLUGIN_SHM
    } else if (type == message_type::shared) {
      view = agent.last_shared();
      view_loaded = true;
      in = view.meta();
      rt = plugin->load_data_view(in, topic,
                                  BlobView{view.data(), view.size()});
#endif
    } else {
      if (dont_block) {
        goto process_output;
      } else {
        return plugin->next_loop_duration; // No message received, wait for next iteration
      }
    }

    switch (rt) {
    case return_type::warning:
      err["warning"]["load_data"] = plugin->error();
      agent.register_event(event_type::message, err);
      [[fallthrough]];
    case return_type::success:
      break; // next step
    case return_type::retry:
      return 0ms; // next iteration
    case return_type::error:
      err["error"]["load_data"] = plugin->error();
      agent.register_event(event_type::message, err);
      count_err++;
      goto status_line;
    case return_type::critical:
      cerr << fg::red << "Critical error loading data: " << plugin->error()
            << fg::reset << endl;
      err["error"]["load_data"] = plugin->error();
      agent.register_event(event_type::message, err);
      agent.runtime()->stop();
      return 0ms;
    }
    // processing data in the plugin
  process_output:
#if MADS_PLUGIN_SHM
    // A ring slot only for new input: an idle pass (non-blocking, nothing
    // received) uses the copying path, so it never takes a slot, and hence
    // never invalidates the payload a slot still holds.
    if (shared_out && type != message_type::none) {
      guard.slot = agent.acquire_slot();
      BlobBuffer buf{guard.slot.data, guard.slot.capacity, 0};
      rt = plugin->process_shared(out, buf);
      if (buf.size > buf.capacity) {
        // Overflow, whatever the return code: the plugin kept its loaded
        // input, so process it again through the copying path.
        guard.release();
        out.clear();
        rt = plugin->process(out, &blob);
      } else {
        slot_bytes = buf.size; // 0: no blob, the guard gives the slot back
        guard.written = slot_bytes > 0;
      }
    } else {
      rt = plugin->process(out, &blob);
    }
    // The producer may have overwritten the input slot meanwhile: then the
    // output may be built from torn data, so it is not published.
    if (view_loaded && !view.valid()) {
      agent.record_torn_view();
      goto status_line;
    }
#else
    rt = plugin->process(out, &blob);
#endif
    if (!err.empty()) out.merge_patch(err);
    switch (rt) {
    case return_type::warning:
      out["warning"]["process"] = plugin->error();
      [[fallthrough]];
    case return_type::success:
      if (out.empty()) {
        out["warning"]["process"] = "Plugin did not return any output";
      }
      break; // next step
    case return_type::retry:
      return plugin->next_loop_duration; // nothing to publish this pass
    case return_type::error:
      err["error"]["process"] = plugin->error();
      agent.register_event(event_type::message, err);
      count_err++;
      goto status_line;
    case return_type::critical:
      cerr << fg::red
            << "Critical error processing data: " << plugin->error()
            << fg::reset << endl;
      err["error"]["process"] = plugin->error();
      agent.register_event(event_type::message, err);
      agent.runtime()->stop();
      return 0ms;
    }
    // publishing data
#if MADS_PLUGIN_SHM
    if (slot_bytes > 0) {
      if (!out.contains("format"))
        out["format"] = "raw";
      auto out_topic = out.value("topic", "");
      agent.publish_slot(guard.slot, slot_bytes, std::move(out), out_topic);
      goto status_line;
    }
#endif
    if (!blob.empty()) {
      if (!out.contains("format"))
        out["format"] = "raw";
      auto out_topic = out.value("topic", "");
      agent.publish(blob, std::move(out), out_topic);
    } else {
      auto out_topic = out.value("topic", "");
      agent.publish(std::move(out), out_topic);
    }
  status_line:
    if (!silent) {
      cerr << "\r\x1b[0KMessages processed: " << fg::green << ++count
            << fg::reset << " total, " << fg::red << count_err << fg::reset
            << " with errors ";
      cerr.flush();
    }
    return plugin->next_loop_duration;
  }, time);
#elif defined(PLUGIN_LOADER_SINK)
  message_type type;
  json in, err;
  return_type rt;
  tuple<string, string, vector<unsigned char>> msg_blob;
  agent.loop([&]() -> chrono::milliseconds {
    type = message_type::none;
    in.clear();
    err.clear();
    try {
      type = agent.receive();
    } catch (const AgentError &e) {
      std::cerr << fg::red << "Error receiving message: " << e.what() 
                << fg::reset << endl;
    }
    if (type == message_type::none) {
      return 0ms; // No message received
    } else if (type == message_type::blob) {
      msg_blob = agent.last_blob();
      in = json::parse(get<1>(msg_blob));
      rt = plugin->load_data(in, agent.last_topic(), &get<2>(msg_blob));
#if MADS_PLUGIN_SHM
    } else if (type == message_type::shared) {
      // The view (and its mapping) lives until the end of this iteration.
      SharedView view = agent.last_shared();
      in = view.meta();
      rt = plugin->load_data_view(in, agent.last_topic(),
                                  BlobView{view.data(), view.size()});
      if (!view.valid()) {
        // Overwritten by the producer while the plugin read it: the plugin
        // may have consumed torn data. Count it and skip the result.
        agent.record_torn_view();
        return 0ms;
      }
#endif
    } else {
      // agent.remote_control();
      if (agent.last_topic() == CONTROL_TOPIC) {
        return 0ms; // Control message, already handled
      }
      // Object fast path (see filter loop): no re-dump / no double parse.
      try {
        in = get<1>(agent.last_json());
      } catch (json::parse_error &e) {
        cerr << fg::red << e.what() << endl
             <<"Error parsing message content:" << fg::reset
             << endl << get<1>(agent.last_message()) << endl;
        return 0ms;
      }
      rt = plugin->load_data(in, agent.last_topic());
    }
    switch (rt) {
    case return_type::warning:
      cerr << fg::yellow << "Warning loading data: " << plugin->error()
           << fg::reset << endl;
      err = {{"warning", {"load_data", plugin->error()}}};
      agent.register_event(event_type::message, err);
      [[fallthrough]];
    case return_type::success:
    case return_type::retry:
      break;
    case return_type::error:
      cerr << fg::red << "Error loading data: " << plugin->error() << fg::reset
           << endl;
      err = {{"error", {"load_data", plugin->error()}}};
      agent.register_event(event_type::message, err);
      count_err++;
      return 0ms;
    case return_type::critical:
      cerr << fg::red << "Critical error loading data: " << plugin->error()
           << fg::reset << endl;
      json e_msg = {{"error", {"load_data", plugin->error()}}};
      agent.register_event(event_type::message, e_msg);
      count_err++;
      agent.runtime()->stop();
      return 0ms;
    }

    if (!silent) {
      cerr << "\r\x1b[0KMessages processed: " << fg::green << ++count
           << fg::reset << " total, " << fg::red << count_err << fg::reset
           << " with errors ";
      cerr.flush();
    }
    return 0ms;
  });
#endif
  cerr << fg::green << "\n" PLUGIN_NAME " plugin stopped" << fg::reset << endl;

  // Cleanup
  agent.register_event(event_type::shutdown);
  agent.disconnect();
  plugin.reset();
  kernel.clear_drivers();

  agent.restart_if_requested(argv);
  return 0;
}
