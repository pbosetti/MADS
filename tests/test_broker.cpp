// Mads::Broker (src/broker.hpp), embedded in the test process.
//
// Port range for this file: 44760-44799. ctest runs every TEST_CASE as its
// own process, in parallel, so each case gets a block of 5 ports of its own
// (and its own discovery room) -- never share a block between cases.

#include <catch2/catch_test_macros.hpp>

#include "broker.hpp"
#include "mads_test_helpers.hpp"

#include <zmq.hpp>
#include <zmq_addon.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Severity = Mads::Broker::Severity;

namespace {

// A settings file for one broker on loopback ports base..base+2, no ipc.
struct TempIni {
  explicit TempIni(uint16_t base, std::string const &extra = "") {
    dir = fs::temp_directory_path() /
          ("mads_broker_" + std::to_string(base) + "_" +
           std::to_string(
               std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    path = dir / "mads.ini";
    std::ofstream(path) << "[agents]\n\n[broker]\n"
                        << "frontend_address = \"" << mads_test::loopback(base)
                        << "\"\n"
                        << "backend_address = \""
                        << mads_test::loopback(base + 1) << "\"\n"
                        << "settings_address = \""
                        << mads_test::loopback(base + 2) << "\"\n"
                        << "ipc = false\n"
                        << extra;
  }
  ~TempIni() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  fs::path dir, path;
};

Mads::Broker::Options options_for(TempIni const &ini, std::string room) {
  Mads::Broker::Options o;
  o.settings_path = ini.path.string();
  o.room = std::move(room);
  return o;
}

// Collects what the broker reports, instead of printing it.
struct Captured {
  void attach(Mads::Broker &broker) {
    broker.on_log = [this](Severity s, std::string const &text) {
      std::lock_guard<std::mutex> lock(mutex);
      lines.push_back({s, text});
    };
    broker.on_endpoint = [this](std::string const &label,
                                std::string const &value) {
      std::lock_guard<std::mutex> lock(mutex);
      endpoints.push_back(label + "=" + value);
    };
  }
  bool logged(std::string const &needle) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto const &l : lines)
      if (l.second.find(needle) != std::string::npos)
        return true;
    return false;
  }
  bool has_endpoint(std::string const &label) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto const &e : endpoints)
      if (e.rfind(label + "=", 0) == 0)
        return true;
    return false;
  }
  std::mutex mutex;
  std::vector<std::pair<Severity, std::string>> lines;
  std::vector<std::string> endpoints;
};

} // namespace

TEST_CASE("Broker: start, serve a settings request, stop twice",
          "[broker]") {
  TempIni ini(44760);
  Mads::Broker broker(options_for(ini, "test_broker_44760"));
  Captured captured;
  captured.attach(broker);

  REQUIRE_FALSE(broker.running());
  broker.start();
  REQUIRE(broker.running());
  CHECK(broker.settings_address() == mads_test::loopback(44762));
  CHECK(broker.settings_ipc().empty());
  CHECK(captured.has_endpoint("Frontend (XSUB)"));
  CHECK(captured.has_endpoint("Settings (ROUTER)"));
  CHECK(captured.logged("Binding broker frontend (XSUB)"));

  {
    // The settings service answers, exactly as an agent sees it.
    zmq::context_t ctx;
    zmq::socket_t req(ctx, zmq::socket_type::req);
    req.set(zmq::sockopt::linger, 0);
    req.set(zmq::sockopt::rcvtimeo, 2000);
    req.connect(mads_test::loopback(44762));
    zmq::multipart_t request;
    request.addstr(Mads::version());
    request.addstr("timecode");
    request.send(req);
    zmq::multipart_t reply;
    REQUIRE(reply.recv(req));
    CHECK(std::stod(reply.at(0).to_string()) > 0.0);
  }

  broker.stop();
  CHECK_FALSE(broker.running());
  CHECK_NOTHROW(broker.stop());
  CHECK_THROWS(broker.start()); // a Broker is started once
}

TEST_CASE("Broker: forwards messages, pause() holds them until resume()",
          "[broker]") {
  TempIni ini(44765);
  Mads::Broker broker(options_for(ini, "test_broker_44765"));
  Captured captured;
  captured.attach(broker);
  broker.start();

  zmq::context_t ctx;
  zmq::socket_t sub(ctx, zmq::socket_type::sub);
  sub.set(zmq::sockopt::linger, 0);
  sub.set(zmq::sockopt::subscribe, "t");
  sub.connect(mads_test::loopback(44766));
  zmq::socket_t pub(ctx, zmq::socket_type::pub);
  pub.set(zmq::sockopt::linger, 0);
  pub.connect(mads_test::loopback(44765));

  auto send = [&](std::string const &payload) {
    zmq::multipart_t m;
    m.addstr("t");
    m.addstr(payload);
    m.send(pub);
  };
  // True once a message carrying `payload` has arrived; anything else that
  // is still in flight (e.g. earlier probes) is discarded.
  auto got = [&](std::string const &payload) {
    while (true) {
      zmq::multipart_t m;
      if (!m.recv(sub, static_cast<int>(zmq::recv_flags::dontwait)))
        return false;
      if (m.size() == 2 && m.at(1).to_string() == payload)
        return true;
    }
  };

  // Publish until the subscription has made it through the broker.
  REQUIRE(mads_test::wait_for([&] {
    send("probe");
    return got("probe");
  }));
  auto stats = broker.statistics();
  REQUIRE(stats.has_value());
  CHECK((*stats)[0] > 0); // frontend messages in
  CHECK((*stats)[6] > 0); // backend messages out

  broker.pause();
  CHECK(broker.paused());
  send("held");
  std::this_thread::sleep_for(300ms);
  CHECK_FALSE(got("held"));

  broker.resume();
  CHECK_FALSE(broker.paused());
  CHECK(mads_test::wait_for([&] { return got("held"); }));
  broker.stop();
  CHECK_FALSE(broker.statistics().has_value());
}

TEST_CASE("Broker: start() throws on a busy port and releases everything",
          "[broker]") {
  TempIni ini(44770);
  zmq::context_t ctx;
  zmq::socket_t squatter(ctx, zmq::socket_type::rep);
  squatter.set(zmq::sockopt::linger, 0);
  squatter.bind(mads_test::loopback(44771)); // the backend port

  {
    Mads::Broker broker(options_for(ini, "test_broker_44770"));
    Captured captured;
    captured.attach(broker);
    try {
      broker.start();
      FAIL("start() should have thrown");
    } catch (std::runtime_error const &e) {
      CHECK(std::string(e.what()).find("could not bind") != std::string::npos);
    }
    CHECK_FALSE(broker.running());
  } // the destructor must return: no thread or socket left behind

  // The frontend port it did bind is free again.
  zmq::socket_t again(ctx, zmq::socket_type::rep);
  again.set(zmq::sockopt::linger, 0);
  CHECK_NOTHROW(again.bind(mads_test::loopback(44770)));
}

TEST_CASE("Broker: an unreadable settings file makes start() throw",
          "[broker]") {
  Mads::Broker::Options o;
  o.settings_path = "/nonexistent/dir/mads.ini";
  o.room = "test_broker_44775";
  Mads::Broker broker(o);
  broker.on_log = [](Severity, std::string const &) {};
  CHECK_THROWS(broker.start());
  CHECK_FALSE(broker.running());
}

TEST_CASE("Broker: the destructor stops a running broker", "[broker]") {
  TempIni ini(44780);
  {
    Mads::Broker broker(options_for(ini, "test_broker_44780"));
    broker.on_log = [](Severity, std::string const &) {};
    broker.start();
    REQUIRE(broker.running());
  }
  zmq::context_t ctx;
  zmq::socket_t again(ctx, zmq::socket_type::rep);
  again.set(zmq::sockopt::linger, 0);
  CHECK_NOTHROW(again.bind(mads_test::loopback(44782)));
}
