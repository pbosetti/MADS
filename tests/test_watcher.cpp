#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "mads_test_helpers.hpp"
#include "watcher.hpp"

namespace fs = std::filesystem;

namespace {

// Returns a fresh, non-colliding path under the system temp directory. Each
// call bumps a static counter so tests run in the same process never clash.
fs::path unique_temp_file(const std::string &tag) {
  static std::atomic<int> counter{0};
  auto n = counter.fetch_add(1);
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return fs::temp_directory_path() /
         ("mads_watcher_" + tag + "_" + std::to_string(stamp) + "_" +
          std::to_string(n) + ".txt");
}

} // namespace

TEST_CASE("Watcher can be constructed and destroyed without watching",
          "[watcher]") {
  auto file_path = unique_temp_file("ctor");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  {
    Mads::Watcher watcher(file_path.string());
    // Constructor/destructor only: no watch() call, so this must not hang
    // and must not throw.
  }

  fs::remove(file_path);
  SUCCEED("constructed and destroyed cleanly");
}

TEST_CASE("Watcher invokes the callback when the watched file is modified",
          "[watcher]") {
  auto file_path = unique_temp_file("fire");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string());
  std::atomic<bool> called{false};
  std::string received;

  std::thread t([&]() {
    watcher.watch([&](const std::string &fn) {
      received = fn;
      called = true;
    });
  });

  // Let the watch thread start and the OS-level watch (inotify/kqueue/etc.)
  // be armed before we mutate the file.
  std::this_thread::sleep_for(std::chrono::milliseconds(250));

  {
    std::ofstream ofs(file_path, std::ios::app);
    ofs << "modified\n";
    ofs.flush();
  }

  bool fired = mads_test::wait_for([&]() { return called.load(); },
                                    std::chrono::milliseconds(2000));
  watcher.stop();
  t.join();
  REQUIRE(fired);
  REQUIRE(received == file_path.string());

  fs::remove(file_path);
}

TEST_CASE("Watcher does not fire when the file is left untouched",
          "[watcher]") {
  auto file_path = unique_temp_file("silent");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string());
  std::atomic<bool> called{false};

  std::thread t([&]() {
    watcher.watch([&](const std::string &) { called = true; });
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(250));

  // No modification: the callback must not fire within a generous window.
  bool fired = mads_test::wait_for([&]() { return called.load(); },
                                    std::chrono::milliseconds(600));
  watcher.stop();
  t.join();
  REQUIRE_FALSE(fired);

  fs::remove(file_path);
}

TEST_CASE("Watcher ignores writes to other files in the same directory",
          "[watcher]") {
  // On Windows the change notification covers the whole directory: the
  // watched file next to a busy one (a broker's mads.ini next to its logs)
  // must still count as untouched.
  auto file_path = unique_temp_file("quiet");
  auto sibling = unique_temp_file("busy");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string());
  std::atomic<bool> called{false};
  std::thread t([&]() {
    watcher.watch([&](const std::string &) { called = true; });
  });

  for (int i = 0; i < 8 && !called; ++i) {
    std::ofstream(sibling, std::ios::app) << "line " << i << "\n";
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
  }
  watcher.stop();
  t.join();
  CHECK_FALSE(called.load());

  fs::remove(file_path);
  fs::remove(sibling);
}

TEST_CASE("Watcher::stop() ends watch() promptly and the watcher is reusable",
          "[watcher]") {
  auto file_path = unique_temp_file("stop");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string());

  for (int round = 0; round < 2; ++round) {
    std::atomic<bool> returned{false};
    std::thread t([&]() {
      watcher.watch([](const std::string &) {});
      returned = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    auto t0 = std::chrono::steady_clock::now();
    watcher.stop();
    bool done = mads_test::wait_for([&]() { return returned.load(); },
                                     std::chrono::milliseconds(3000));
    t.join();
    auto elapsed = std::chrono::steady_clock::now() - t0;
    REQUIRE(done);
    REQUIRE(elapsed < std::chrono::milliseconds(3000));
  }

  fs::remove(file_path);
}

TEST_CASE("a process-wide stop request also ends watch()", "[watcher]") {
  mads_test::RunningGuard guard;
  auto file_path = unique_temp_file("procstop");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string());
  std::atomic<bool> returned{false};
  std::thread t([&]() {
    watcher.watch([](const std::string &) {});
    returned = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(150));

  Mads::Runtime::stop_process();
  bool done = mads_test::wait_for([&]() { return returned.load(); },
                                   std::chrono::milliseconds(3000));
  t.join();
  REQUIRE(done);

  fs::remove(file_path);
}

TEST_CASE("Watcher keeps watching after the file is replaced by a rename",
          "[watcher]") {
  // Editors and Mads::Ini::FileSource save by writing a temporary file and
  // renaming it over the original. inotify/kqueue watch the old inode, so the
  // watch must be re-armed on the path, or every later change is missed.
  auto file_path = unique_temp_file("replace");
  {
    std::ofstream ofs(file_path);
    ofs << "initial\n";
  }

  Mads::Watcher watcher(file_path.string(), std::chrono::milliseconds(100));
  std::atomic<int> calls{0};
  std::thread t([&]() {
    watcher.watch([&](const std::string &) { ++calls; });
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(250));

  // 1. Atomic replace.
  auto tmp_path = file_path;
  tmp_path += ".tmp";
  {
    std::ofstream ofs(tmp_path);
    ofs << "replaced\n";
  }
  fs::rename(tmp_path, file_path);
  bool seen_replace = mads_test::wait_for([&]() { return calls.load() >= 1; },
                                          std::chrono::milliseconds(3000));

  // 2. In-place change of the new file. Wait past the Windows debounce (1 s)
  // so the two changes are reported separately everywhere.
  std::this_thread::sleep_for(std::chrono::milliseconds(1200));
  const int before = calls.load();
  {
    std::ofstream ofs(file_path, std::ios::app);
    ofs << "modified after replace\n";
  }
  bool seen_modify = mads_test::wait_for(
      [&]() { return calls.load() > before; }, std::chrono::milliseconds(3000));

  watcher.stop();
  t.join();
  fs::remove(file_path);
  REQUIRE(seen_replace);
  REQUIRE(seen_modify);
}
