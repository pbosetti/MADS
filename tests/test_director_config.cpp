// Unit tests for src/director_config.hpp/.cpp -- pure parsing/validation/
// expansion/ordering of director.toml, no ZMQ/processes involved. Covers:
//   - parse_duration() / parse_ready_spec() as standalone pure functions
//   - fixture conformance (tests/fixtures/director/*.toml) against the
//     schema confirmed against mads_director v2.4.2 (see the top comment in
//     src/director_config.cpp)
//   - scale expansion, ${PWD}/${ID} substitution (including the
//     `base_instance_id` offset), after-ordering, cycle detection,
//     enabled=false, unknown-key leniency, malformed-file rejection.
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "detail/director_config.hpp"
#include "detail/embedded_broker.hpp"

namespace fs = std::filesystem;

namespace {

fs::path fixture(const std::string &name) {
  return fs::path(MADS_TEST_FIXTURES_DIR) / "director" / name;
}

// Writes inline TOML content to a scratch file for malformed-input /
// cycle-detection cases that don't belong in the "realistic" fixtures dir.
fs::path write_temp_toml(const std::string &content, const std::string &tag) {
  auto path = fs::temp_directory_path() /
             ("mads_test_director_" + tag + ".toml");
  std::ofstream out(path, std::ios::trunc);
  out << content;
  out.close();
  return path;
}

const Mads::ProcessConfig *find_proc(const Mads::DirectorConfig &config,
                                     const std::string &name) {
  for (const auto &p : config.processes) {
    if (p.name == name) return &p;
  }
  return nullptr;
}

int index_of(const Mads::DirectorConfig &config, const std::string &name) {
  for (size_t i = 0; i < config.processes.size(); ++i) {
    if (config.processes[i].name == name) return static_cast<int>(i);
  }
  return -1;
}

} // namespace

// ---------------------------------------------------------------------------
// parse_duration
// ---------------------------------------------------------------------------

TEST_CASE("parse_duration parses supported units", "[director_config]") {
  using namespace std::chrono_literals;
  REQUIRE(Mads::parse_duration("500ms") == 500ms);
  REQUIRE(Mads::parse_duration("2s") == 2000ms);
  REQUIRE(Mads::parse_duration("1.5s") == 1500ms);
  REQUIRE(Mads::parse_duration("3m") == 180000ms);
  REQUIRE(Mads::parse_duration("5") == 5000ms); // bare number == seconds
  REQUIRE(Mads::parse_duration("0") == 0ms);
  REQUIRE(Mads::parse_duration("  250ms  ") == 250ms); // surrounding whitespace
}

TEST_CASE("parse_duration rejects malformed input", "[director_config]") {
  REQUIRE_FALSE(Mads::parse_duration("").has_value());
  REQUIRE_FALSE(Mads::parse_duration("abc").has_value());
  REQUIRE_FALSE(Mads::parse_duration("5x").has_value());
  REQUIRE_FALSE(Mads::parse_duration("-5s").has_value());
  REQUIRE_FALSE(Mads::parse_duration("5.5.5s").has_value());
}

// ---------------------------------------------------------------------------
// parse_ready_spec
// ---------------------------------------------------------------------------

TEST_CASE("parse_ready_spec parses all four probe kinds", "[director_config]") {
  std::string err;

  auto broker = Mads::parse_ready_spec("broker", &err);
  REQUIRE(broker.has_value());
  REQUIRE(broker->kind == Mads::ReadyKind::Broker);
  REQUIRE(broker->broker_uri == Mads::kDefaultBrokerProbeUri);

  auto broker_uri = Mads::parse_ready_spec("broker:tcp://localhost:9999", &err);
  REQUIRE(broker_uri.has_value());
  REQUIRE(broker_uri->broker_uri == "tcp://localhost:9999");

  auto port = Mads::parse_ready_spec("port:8080", &err);
  REQUIRE(port.has_value());
  REQUIRE(port->kind == Mads::ReadyKind::Port);
  REQUIRE(port->port == 8080);

  auto log = Mads::parse_ready_spec("log:^ready$", &err);
  REQUIRE(log.has_value());
  REQUIRE(log->kind == Mads::ReadyKind::Log);
  REQUIRE(log->log_pattern == "^ready$");

  auto delay = Mads::parse_ready_spec("delay:500ms", &err);
  REQUIRE(delay.has_value());
  REQUIRE(delay->kind == Mads::ReadyKind::Delay);
  REQUIRE(delay->delay == std::chrono::milliseconds(500));
}

TEST_CASE("parse_ready_spec rejects malformed values", "[director_config]") {
  std::string err;
  REQUIRE_FALSE(Mads::parse_ready_spec("", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("bogus", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("port:not-a-number", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("port:99999", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("log:", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("log:(unclosed", &err).has_value());
  REQUIRE_FALSE(Mads::parse_ready_spec("delay:notaduration", &err).has_value());
  REQUIRE(!err.empty());
}

// ---------------------------------------------------------------------------
// Fixture conformance
// ---------------------------------------------------------------------------

TEST_CASE("simple.toml: single process, no dependencies", "[director_config]") {
  std::string error;
  auto config = Mads::load_director_config(fixture("simple.toml").string(), &error);
  REQUIRE(config.has_value());
  REQUIRE(error.empty());
  REQUIRE(config->processes.size() == 1);
  REQUIRE(config->processes[0].name == "worker");
  REQUIRE(config->processes[0].command ==
         "mads worker -s tcp://localhost:9092");
  REQUIRE(config->processes[0].enabled);
  REQUIRE(config->processes[0].after.empty());
  REQUIRE_FALSE(config->processes[0].ready.has_value());
}

TEST_CASE("multi_after.toml: after-ordering, scale, enabled=false",
         "[director_config]") {
  std::string error;
  auto config =
      Mads::load_director_config(fixture("multi_after.toml").string(), &error);
  REQUIRE(config.has_value());
  REQUIRE(error.empty());
  REQUIRE(config->sample_rate_seconds == 2.0);

  // scale=2 on [api] expands to api[1]/api[2]; db has no scale so stays "db".
  REQUIRE(find_proc(*config, "db") != nullptr);
  REQUIRE(find_proc(*config, "api[1]") != nullptr);
  REQUIRE(find_proc(*config, "api[2]") != nullptr);
  REQUIRE(find_proc(*config, "api") == nullptr); // no bare name once scaled
  REQUIRE(find_proc(*config, "worker") != nullptr);
  REQUIRE(config->processes.size() == 4);

  // after-ordering: db before both api instances, both api instances before
  // worker (worker's `after = "api"` expands to *all* api instances).
  REQUIRE(index_of(*config, "db") < index_of(*config, "api[1]"));
  REQUIRE(index_of(*config, "db") < index_of(*config, "api[2]"));
  REQUIRE(index_of(*config, "api[1]") < index_of(*config, "worker"));
  REQUIRE(index_of(*config, "api[2]") < index_of(*config, "worker"));

  const auto *worker = find_proc(*config, "worker");
  REQUIRE(worker != nullptr);
  REQUIRE_FALSE(worker->enabled); // enabled=false is parsed, not filtered out
  REQUIRE(worker->tty);
  std::vector<std::string> deps = worker->after;
  std::sort(deps.begin(), deps.end());
  REQUIRE(deps == std::vector<std::string>{"api[1]", "api[2]"});

  const auto *db = find_proc(*config, "db");
  REQUIRE(db->relaunch);
  REQUIRE(db->after.empty());
}

TEST_CASE("scale_templating.toml: ${PWD}/${ID} substitution per instance",
         "[director_config]") {
  std::string error;
  auto config = Mads::load_director_config(
      fixture("scale_templating.toml").string(), &error);
  REQUIRE(config.has_value());

  const auto *db = find_proc(*config, "db");
  REQUIRE(db != nullptr);
  REQUIRE(db->instance_id == 0);
  // ${PWD} resolves to the instance's own workdir; ${ID} is the 0-based index.
  REQUIRE(db->command ==
         "./bin/db --port 5432 --wd=" + db->workdir + " --id=0");
  REQUIRE(fs::path(db->workdir).filename() == "db");

  const auto *api1 = find_proc(*config, "api[1]");
  const auto *api2 = find_proc(*config, "api[2]");
  const auto *api3 = find_proc(*config, "api[3]");
  REQUIRE(api1 != nullptr);
  REQUIRE(api2 != nullptr);
  REQUIRE(api3 != nullptr);
  REQUIRE(api1->instance_id == 0);
  REQUIRE(api2->instance_id == 1);
  REQUIRE(api3->instance_id == 2);
  REQUIRE(api1->command.find("--id=0") != std::string::npos);
  REQUIRE(api2->command.find("--id=1") != std::string::npos);
  REQUIRE(api3->command.find("--id=2") != std::string::npos);
  // All three instances share one workdir (scale doesn't fan out `workdir`).
  REQUIRE(api1->workdir == api2->workdir);
  REQUIRE(api1->workdir == api3->workdir);
  REQUIRE(fs::path(api1->workdir).filename() == "api");
  REQUIRE(api1->command.find("--wd=" + api1->workdir) != std::string::npos);

  std::vector<std::string> after = api1->after;
  REQUIRE(after == std::vector<std::string>{"db"});
}

TEST_CASE("base_instance_id.toml: ${ID} is offset by base_instance_id",
         "[director_config]") {
  std::string error;
  std::vector<std::string> warnings;
  auto config = Mads::load_director_config(
      fixture("base_instance_id.toml").string(), &error, &warnings);
  REQUIRE(config.has_value());
  // The key is part of Director's own schema (v2.4.2), so it must not be
  // reported as an unknown key.
  REQUIRE(warnings.empty());

  // No base_instance_id -> unchanged 0-based behaviour.
  const auto *broker = find_proc(*config, "broker");
  REQUIRE(broker != nullptr);
  REQUIRE(broker->instance_id == 0);
  REQUIRE(broker->command == "mads-broker --id=0");

  // scale=3 with base_instance_id=10 -> ${ID} 10, 11, 12, while the instance
  // names stay 1-based (perf_assess[1..3]).
  const auto *p1 = find_proc(*config, "perf_assess[1]");
  const auto *p2 = find_proc(*config, "perf_assess[2]");
  const auto *p3 = find_proc(*config, "perf_assess[3]");
  REQUIRE(p1 != nullptr);
  REQUIRE(p2 != nullptr);
  REQUIRE(p3 != nullptr);
  REQUIRE(p1->instance_id == 10);
  REQUIRE(p2->instance_id == 11);
  REQUIRE(p3->instance_id == 12);
  REQUIRE(p1->command == "mads-perf_assess -p10 -id=\"perf_assess_10\"");
  REQUIRE(p2->command == "mads-perf_assess -p10 -id=\"perf_assess_11\"");
  REQUIRE(p3->command == "mads-perf_assess -p10 -id=\"perf_assess_12\"");

  // base_instance_id applies to an unscaled process too (scale defaults to 1).
  const auto *worker = find_proc(*config, "worker");
  REQUIRE(worker != nullptr);
  REQUIRE(worker->instance_id == 7);
  REQUIRE(worker->command == "mads-worker --id=7");
}

TEST_CASE("base_instance_id defaults to 0 when omitted", "[director_config]") {
  auto path = write_temp_toml(
      "[api]\ncommand = \"./api --id=${ID}\"\nscale = 2\n", "no_base_id");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE(config.has_value());
  REQUIRE(find_proc(*config, "api[1]")->instance_id == 0);
  REQUIRE(find_proc(*config, "api[2]")->instance_id == 1);
  REQUIRE(find_proc(*config, "api[1]")->command == "./api --id=0");
  REQUIRE(find_proc(*config, "api[2]")->command == "./api --id=1");
  fs::remove(path);
}

/* ---- DirectorLoadOptions::base_instance_id (the --base-instance-id flag) --
   The override has to be applied during expansion, not after: `${ID}` is
   already substituted into each instance's command by the time the loader
   returns. These pin that it reaches the commands, not just instance_id. */

TEST_CASE("base_instance_id override replaces every section's value, set or "
          "not",
          "[director_config]") {
  Mads::DirectorLoadOptions options;
  options.base_instance_id = 100;
  std::string error;
  std::vector<std::string> warnings;
  auto config = Mads::load_director_config(
      fixture("base_instance_id.toml").string(), &error, &warnings, options);
  REQUIRE(config.has_value());
  REQUIRE(warnings.empty());

  // The fixture mixes all three cases: a section with no key, one with 10 and
  // one with 7. The override must flatten all of them to the same base.
  const auto *broker = find_proc(*config, "broker");
  REQUIRE(broker != nullptr);
  REQUIRE(broker->instance_id == 100);
  REQUIRE(broker->command == "mads-broker --id=100");

  // Overriding shifts the whole scaled run, keeping it contiguous, and the
  // instance *names* stay 1-based exactly as without an override.
  REQUIRE(find_proc(*config, "perf_assess[1]")->instance_id == 100);
  REQUIRE(find_proc(*config, "perf_assess[2]")->instance_id == 101);
  REQUIRE(find_proc(*config, "perf_assess[3]")->instance_id == 102);
  REQUIRE(find_proc(*config, "perf_assess[2]")->command ==
          "mads-perf_assess -p10 -id=\"perf_assess_101\"");

  // A section that set 7 explicitly is overridden too, not left alone.
  REQUIRE(find_proc(*config, "worker")->instance_id == 100);
  REQUIRE(find_proc(*config, "worker")->command == "mads-worker --id=100");
}

TEST_CASE("an unset base_instance_id override leaves the file's own values "
          "alone",
          "[director_config]") {
  // The defaulted parameter must be a no-op, or every existing caller
  // (mads doctor --plan among them) would silently renumber to 0.
  Mads::DirectorLoadOptions options; // base_instance_id stays nullopt
  std::string error;
  auto config = Mads::load_director_config(
      fixture("base_instance_id.toml").string(), &error, nullptr, options);
  REQUIRE(config.has_value());
  REQUIRE(find_proc(*config, "broker")->instance_id == 0);
  REQUIRE(find_proc(*config, "perf_assess[1]")->instance_id == 10);
  REQUIRE(find_proc(*config, "worker")->instance_id == 7);
}

TEST_CASE("a base_instance_id override of 0 is honoured, not treated as unset",
          "[director_config]") {
  // std::optional, not a sentinel: `--base-instance-id 0` is a real request to
  // renumber sections that ask for 10 and 7 back down to 0.
  Mads::DirectorLoadOptions options;
  options.base_instance_id = 0;
  std::string error;
  auto config = Mads::load_director_config(
      fixture("base_instance_id.toml").string(), &error, nullptr, options);
  REQUIRE(config.has_value());
  REQUIRE(find_proc(*config, "perf_assess[1]")->instance_id == 0);
  REQUIRE(find_proc(*config, "perf_assess[3]")->instance_id == 2);
  REQUIRE(find_proc(*config, "worker")->instance_id == 0);
  REQUIRE(find_proc(*config, "worker")->command == "mads-worker --id=0");
}

TEST_CASE("a negative base_instance_id override is rejected",
          "[director_config]") {
  Mads::DirectorLoadOptions options;
  options.base_instance_id = -1;
  std::string error;
  auto config = Mads::load_director_config(
      fixture("base_instance_id.toml").string(), &error, nullptr, options);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("base_instance_id") != std::string::npos);
}

TEST_CASE("a negative base_instance_id is rejected", "[director_config]") {
  auto path = write_temp_toml(
      "[api]\ncommand = \"echo hi\"\nbase_instance_id = -1\n",
      "negative_base_id");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("base_instance_id") != std::string::npos);
  REQUIRE(error.find("api") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("with_ready.toml: ready key parsed for all four kinds",
         "[director_config]") {
  std::string error;
  auto config =
      Mads::load_director_config(fixture("with_ready.toml").string(), &error);
  REQUIRE(config.has_value());

  const auto *broker = find_proc(*config, "broker");
  REQUIRE(broker->ready.has_value());
  REQUIRE(broker->ready->kind == Mads::ReadyKind::Broker);

  const auto *logger = find_proc(*config, "logger");
  REQUIRE(logger->ready.has_value());
  REQUIRE(logger->ready->kind == Mads::ReadyKind::Delay);
  REQUIRE(logger->ready->delay == std::chrono::milliseconds(500));

  const auto *api = find_proc(*config, "api");
  REQUIRE(api->ready.has_value());
  REQUIRE(api->ready->kind == Mads::ReadyKind::Port);
  REQUIRE(api->ready->port == 8080);

  const auto *watcher = find_proc(*config, "watcher");
  REQUIRE(watcher->ready.has_value());
  REQUIRE(watcher->ready->kind == Mads::ReadyKind::Log);
  REQUIRE(watcher->ready->log_pattern == "^ready$");
}

TEST_CASE("unknown_keys.toml: unrecognized keys are ignored, not fatal, and "
         "logged as warnings",
         "[director_config]") {
  std::string error;
  std::vector<std::string> warnings;
  auto config = Mads::load_director_config(fixture("unknown_keys.toml").string(),
                                          &error, &warnings);
  REQUIRE(config.has_value());
  REQUIRE(error.empty());
  REQUIRE(config->processes.size() == 1);
  REQUIRE(config->sample_rate_seconds == 1.0);

  REQUIRE(warnings.size() == 2);
  bool saw_director_key = false, saw_process_key = false;
  for (const auto &w : warnings) {
    if (w.find("some_future_gui_only_key") != std::string::npos) saw_director_key = true;
    if (w.find("some_future_key") != std::string::npos) saw_process_key = true;
  }
  REQUIRE(saw_director_key);
  REQUIRE(saw_process_key);
}

// ---------------------------------------------------------------------------
// Cycle detection
// ---------------------------------------------------------------------------

TEST_CASE("a two-node after cycle is rejected", "[director_config]") {
  auto path = write_temp_toml(R"([a]
command = "echo a"
after = "b"

[b]
command = "echo b"
after = "a"
)",
                              "cycle2");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("cycle") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("a process that depends on itself is rejected", "[director_config]") {
  auto path = write_temp_toml(R"([a]
command = "echo a"
after = "a"
)",
                              "self_cycle");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("cycle") != std::string::npos);
  fs::remove(path);
}

// ---------------------------------------------------------------------------
// Malformed files rejected with a useful error message
// ---------------------------------------------------------------------------

TEST_CASE("missing 'command' is rejected with a clear message", "[director_config]") {
  auto path = write_temp_toml("[api]\nafter = \"\"\n", "missing_command");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("command") != std::string::npos);
  REQUIRE(error.find("api") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("invalid scale is rejected", "[director_config]") {
  auto path = write_temp_toml("[api]\ncommand = \"echo hi\"\nscale = 0\n",
                              "invalid_scale");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("scale") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("unknown 'after' target is rejected", "[director_config]") {
  auto path = write_temp_toml(
      "[api]\ncommand = \"echo hi\"\nafter = \"nonexistent\"\n", "bad_after");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("nonexistent") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("duplicate process names are rejected", "[director_config]") {
  // Two [api] sections. TOML itself forbids redefining a table (toml++
  // raises this as a parse error before our own explicit duplicate-name
  // guard in load_director_config() ever runs), so this asserts on the
  // observable, user-facing contract -- a director.toml naming the same
  // process twice is rejected either way -- rather than on which layer
  // catches it.
  auto path = write_temp_toml(
      "[api]\ncommand = \"echo 1\"\n\n[api]\ncommand = \"echo 2\"\n", "dup_a");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE_FALSE(error.empty());
  fs::remove(path);
}

TEST_CASE("invalid 'ready' value is rejected with the process name in the "
         "message",
         "[director_config]") {
  auto path = write_temp_toml(
      "[api]\ncommand = \"echo hi\"\nready = \"bogus\"\n", "bad_ready");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE(error.find("api") != std::string::npos);
  REQUIRE(error.find("ready") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("malformed TOML syntax is rejected with a parse error message",
         "[director_config]") {
  auto path = write_temp_toml("[api\ncommand = \"echo hi\"\n", "bad_syntax");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE_FALSE(error.empty());
  fs::remove(path);
}

TEST_CASE("a file with no process sections is rejected", "[director_config]") {
  auto path = write_temp_toml("[director]\nsample_rate = 1.0\n", "no_processes");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE_FALSE(error.empty());
  fs::remove(path);
}

TEST_CASE("a nonexistent file is rejected", "[director_config]") {
  std::string error;
  auto config = Mads::load_director_config("/nonexistent/path/director.toml",
                                          &error);
  REQUIRE_FALSE(config.has_value());
  REQUIRE_FALSE(error.empty());
}

// ---------------------------------------------------------------------------
// Absolute workdir is respected as-is (not resolved against base_dir)
// ---------------------------------------------------------------------------

TEST_CASE("an absolute workdir is used verbatim", "[director_config]") {
#ifdef _WIN32
  const std::string abs_dir = "C:\\mads\\workdir";
#else
  const std::string abs_dir = "/tmp/mads_test_abs_workdir";
#endif
  // A TOML literal (single-quoted) string does no escape processing, unlike
  // a basic (double-quoted) one, which would reject the backslashes in a
  // Windows path (`\m`/`\w` are not valid TOML escapes). Used on both
  // branches for simplicity -- a literal string is equally valid for the
  // POSIX path too.
  auto path = write_temp_toml(
      "[api]\ncommand = \"echo hi\"\nworkdir = '" + abs_dir + "'\n",
      "abs_workdir");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE(config.has_value());
  REQUIRE(config->processes[0].workdir == fs::path(abs_dir).string());
  fs::remove(path);
}

// ---------------------------------------------------------------------------
// Embedded broker: a `[broker]` section without `command`
// ---------------------------------------------------------------------------

TEST_CASE("an empty [broker] is an embedded broker that 'after' can name",
          "[director_config]") {
  auto path = write_temp_toml("[broker]\n"
                              "[api]\ncommand = \"echo api\"\n"
                              "after = \"broker\"\nscale = 2\n",
                              "embedded_empty");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE(config.has_value());
  REQUIRE(config->broker.has_value());
  CHECK(config->broker->settings.empty());
  CHECK_FALSE(config->broker->retry_discovery);
  REQUIRE(config->processes.size() == 2);
  CHECK(find_proc(*config, "broker") == nullptr);
  for (const auto &p : config->processes) {
    CHECK(p.after == std::vector<std::string>{"broker"});
  }
  fs::remove(path);
}

TEST_CASE("an embedded [broker] alone is a valid config", "[director_config]") {
  auto path = write_temp_toml("[broker]\n", "embedded_alone");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE(config.has_value());
  CHECK(config->broker.has_value());
  CHECK(config->processes.empty());
  fs::remove(path);
}

TEST_CASE("embedded [broker] keys are parsed, unknown ones warned about",
          "[director_config]") {
  auto path = write_temp_toml("[broker]\nsettings = \"cfg/my.ini\"\n"
                              "section = \"hub\"\nroom = \"lab\"\n"
                              "crypto = \"broker\"\nkeys_dir = \"keys\"\n"
                              "retry_discovery = true\nrelaunch = true\n",
                              "embedded_keys");
  std::string error;
  std::vector<std::string> warnings;
  auto config = Mads::load_director_config(path.string(), &error, &warnings);
  REQUIRE(config.has_value());
  REQUIRE(config->broker.has_value());
  const auto &b = *config->broker;
  CHECK(b.settings == "cfg/my.ini");
  CHECK(b.section == "hub");
  CHECK(b.room == "lab");
  CHECK(b.crypto == "broker");
  CHECK(b.keys_dir == "keys");
  CHECK(b.retry_discovery);
  REQUIRE(warnings.size() == 1);
  CHECK(warnings[0].find("relaunch") != std::string::npos);

  const auto opts = Mads::embedded_broker_options(b, config->base_dir);
  CHECK(fs::path(opts.settings_path) == config->base_dir / "cfg/my.ini");
  CHECK(opts.section == "hub");
  CHECK(opts.room == "lab");
  CHECK(opts.crypto_key == "broker");
  CHECK(opts.keys_dir == config->base_dir / "keys");
  CHECK(opts.retry_discovery);

  // The "Copy TOML" text loads back to the same settings.
  auto again_path =
      write_temp_toml(Mads::embedded_broker_toml(b), "embedded_roundtrip");
  auto again = Mads::load_director_config(again_path.string(), &error);
  REQUIRE(again.has_value());
  REQUIRE(again->broker.has_value());
  CHECK(again->broker->settings == b.settings);
  CHECK(again->broker->section == b.section);
  CHECK(again->broker->room == b.room);
  CHECK(again->broker->crypto == b.crypto);
  CHECK(again->broker->keys_dir == b.keys_dir);
  CHECK(again->broker->retry_discovery == b.retry_discovery);
  fs::remove(path);
  fs::remove(again_path);
}

TEST_CASE("an embedded [broker] key of the wrong type is rejected",
          "[director_config]") {
  auto path = write_temp_toml("[broker]\nroom = 3\n", "embedded_bad_type");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE_FALSE(config.has_value());
  CHECK(error.find("room") != std::string::npos);
  fs::remove(path);
}

TEST_CASE("a [broker] with 'command' is still an ordinary process",
          "[director_config]") {
  auto path = write_temp_toml("[broker]\ncommand = \"mads broker\"\n"
                              "[api]\ncommand = \"echo\"\nafter = \"broker\"\n",
                              "external_broker");
  std::string error;
  auto config = Mads::load_director_config(path.string(), &error);
  REQUIRE(config.has_value());
  CHECK_FALSE(config->broker.has_value());
  REQUIRE(find_proc(*config, "broker") != nullptr);
  CHECK(index_of(*config, "broker") < index_of(*config, "api"));
  fs::remove(path);
}
