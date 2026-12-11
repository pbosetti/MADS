#include "gui_app.hpp"

#include "detail/director_config.hpp"
#include "detail/embedded_broker.hpp"
#include "embedded_broker_host.hpp"
#include "example_config.hpp"
#include "process_manager.hpp"

#include <portable-file-dialogs.h>

#include <imgui.h>
#include <backends/imgui_impl_glfw.h>
#include <backends/imgui_impl_opengl3.h>

#include <GLFW/glfw3.h>

#include "gui_style.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <optional>
#include <sstream>
#include <toml++/toml.hpp>
#include <utility>
#include <system_error>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <limits.h>
#include <unistd.h>
#endif

#ifndef DIRECTOR_CMD_PREFIX
#define DIRECTOR_CMD_PREFIX ""
#endif

namespace {

constexpr ImVec4 kActiveProcessColor = MadsGui::kOkColor;

std::string runtime_label(const ProcessRuntimeView& view) {
  if (view.running) {
    if (view.pid > 0) {
      return "running - " + std::to_string(view.pid);
    }
    return "running";
  }
  if (!view.enabled && !view.ever_started) {
    return "autostart disabled";
  }
  if (!view.ever_started) {
    return "pending";
  }
  return "exited(" + std::to_string(view.exit_code) + ")";
}

std::string process_list_label(const ProcessRuntimeView& view) {
  if (view.pid > 0) {
    return view.name + "  [pid " + std::to_string(view.pid) + "]";
  }
  return view.name + "  [pid -]";
}

std::string format_bytes(std::uint64_t bytes) {
  static const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  double value = static_cast<double>(bytes);
  int unit = 0;
  while (value >= 1024.0 && unit < 4) {
    value /= 1024.0;
    ++unit;
  }

  char buffer[64];
  if (unit == 0) {
    std::snprintf(buffer, sizeof(buffer), "%.0f %s", value, kUnits[unit]);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.2f %s", value, kUnits[unit]);
  }
  return std::string(buffer);
}

std::size_t clamp_selected(ProcessManager* manager, std::size_t selected) {
  if (manager->process_count() == 0) {
    return 0;
  }
  return std::min(selected, manager->process_count() - 1);
}

struct AnsiStyleState {
  ImVec4 color = ImVec4(0.92f, 0.92f, 0.92f, 1.0f);
};

ImVec4 ansi_color(int code) {
  switch (code) {
    case 30:
      return ImVec4(0.00f, 0.00f, 0.00f, 1.0f);
    case 31:
      return ImVec4(0.88f, 0.27f, 0.27f, 1.0f);
    case 32:
      return ImVec4(0.35f, 0.82f, 0.38f, 1.0f);
    case 33:
      return ImVec4(0.94f, 0.83f, 0.36f, 1.0f);
    case 34:
      return ImVec4(0.43f, 0.61f, 0.93f, 1.0f);
    case 35:
      return ImVec4(0.82f, 0.47f, 0.89f, 1.0f);
    case 36:
      return ImVec4(0.34f, 0.82f, 0.84f, 1.0f);
    case 37:
      return ImVec4(0.86f, 0.86f, 0.86f, 1.0f);
    case 90:
      return ImVec4(0.42f, 0.42f, 0.42f, 1.0f);
    case 91:
      return ImVec4(1.00f, 0.46f, 0.46f, 1.0f);
    case 92:
      return ImVec4(0.52f, 1.00f, 0.58f, 1.0f);
    case 93:
      return ImVec4(1.00f, 0.93f, 0.52f, 1.0f);
    case 94:
      return ImVec4(0.56f, 0.73f, 1.00f, 1.0f);
    case 95:
      return ImVec4(0.92f, 0.60f, 1.00f, 1.0f);
    case 96:
      return ImVec4(0.52f, 1.00f, 1.00f, 1.0f);
    case 97:
      return ImVec4(1.00f, 1.00f, 1.00f, 1.0f);
    default:
      return ImVec4(0.92f, 0.92f, 0.92f, 1.0f);
  }
}

void apply_sgr_code(int code, AnsiStyleState* state) {
  if (code == 0 || code == 39) {
    state->color = ImVec4(0.92f, 0.92f, 0.92f, 1.0f);
    return;
  }
  if ((code >= 30 && code <= 37) || (code >= 90 && code <= 97)) {
    state->color = ansi_color(code);
  }
}

void render_ansi_line(const std::string& line, AnsiStyleState* state) {
  std::string chunk;
  bool first_chunk = true;

  auto flush_chunk = [&]() {
    if (chunk.empty()) {
      return;
    }
    if (!first_chunk) {
      ImGui::SameLine(0.0f, 0.0f);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, state->color);
    ImGui::TextUnformatted(chunk.c_str());
    ImGui::PopStyleColor();
    chunk.clear();
    first_chunk = false;
  };

  std::size_t i = 0;
  while (i < line.size()) {
    if (line[i] == '\x1b' && i + 1 < line.size() && line[i + 1] == '[') {
      flush_chunk();
      i += 2;
      std::string code_text;
      while (i < line.size() && (line[i] < '@' || line[i] > '~')) {
        code_text.push_back(line[i]);
        ++i;
      }
      if (i >= line.size()) {
        break;
      }
      const char command = line[i];
      ++i;

      if (command != 'm') {
        if (command == 'K') {
          chunk.clear();
        }
        continue;
      }

      if (code_text.empty()) {
        apply_sgr_code(0, state);
        continue;
      }

      std::size_t start = 0;
      while (start <= code_text.size()) {
        const std::size_t sep = code_text.find(';', start);
        const std::size_t end = (sep == std::string::npos) ? code_text.size() : sep;
        const std::string token = code_text.substr(start, end - start);
        if (token.empty()) {
          apply_sgr_code(0, state);
        } else {
          apply_sgr_code(std::atoi(token.c_str()), state);
        }
        if (sep == std::string::npos) {
          break;
        }
        start = sep + 1;
      }
      continue;
    }

    chunk.push_back(line[i]);
    ++i;
  }

  flush_chunk();
  if (first_chunk) {
    ImGui::TextUnformatted("");
  }
}

std::string strip_ansi_sequences(const std::string& text) {
  std::string out;
  out.reserve(text.size());

  std::size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
      i += 2;
      while (i < text.size() && (text[i] < '@' || text[i] > '~')) {
        ++i;
      }
      if (i < text.size()) {
        ++i;
      }
      continue;
    }
    out.push_back(text[i]);
    ++i;
  }

  return out;
}

std::string compose_plain_log_text(const ProcessRuntimeView& view) {
  std::string text;
  for (const auto& line : view.logs) {
    text += strip_ansi_sequences(line);
    text.push_back('\n');
  }
  if (!view.live_line.empty()) {
    text += strip_ansi_sequences(view.live_line);
  }
  return text;
}

std::filesystem::path current_executable_path() {
#if defined(_WIN32)
  std::wstring buffer(512, L'\0');
  while (true) {
    const DWORD copied = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (copied == 0) {
      return {};
    }
    if (copied < buffer.size()) {
      buffer.resize(copied);
      return std::filesystem::path(buffer);
    }
    buffer.resize(buffer.size() * 2);
  }
#elif defined(__APPLE__)
  uint32_t size = 0;
  (void)_NSGetExecutablePath(nullptr, &size);
  if (size == 0) {
    return {};
  }
  std::vector<char> buffer(size);
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return {};
  }
  std::error_code ec;
  const auto canonical = std::filesystem::weakly_canonical(std::filesystem::path(buffer.data()), ec);
  if (!ec) {
    return canonical;
  }
  return std::filesystem::path(buffer.data());
#elif defined(__linux__)
  std::array<char, PATH_MAX> buffer {};
  const auto copied = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (copied <= 0) {
    return {};
  }
  buffer[static_cast<std::size_t>(copied)] = '\0';
  return std::filesystem::path(buffer.data());
#else
  return {};
#endif
}

std::filesystem::path executable_directory(const std::string& executable_path) {
  const std::filesystem::path runtime_path = current_executable_path();
  if (!runtime_path.empty() && runtime_path.has_parent_path()) {
    return runtime_path.parent_path();
  }

  const std::filesystem::path configured_path(executable_path);
  if (configured_path.has_parent_path()) {
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(configured_path, ec);
    if (!ec && absolute.has_parent_path()) {
      return absolute.parent_path();
    }
    return configured_path.parent_path();
  }

  return {};
}

// ---------------------------------------------------------------------------
// Embedded broker panel
// ---------------------------------------------------------------------------

using TextField = std::array<char, 1024>;

void fill_field(TextField* field, const std::string& text) {
  field->fill('\0');
  text.copy(field->data(), std::min(text.size(), field->size() - 1));
}

// The options form edits a copy; Apply hands it to the host (session only).
struct BrokerDraft {
  TextField settings{}, section{}, room{}, crypto{}, keys_dir{};
  bool retry_discovery = false;

  static BrokerDraft from(const Mads::EmbeddedBrokerConfig& cfg) {
    BrokerDraft draft;
    fill_field(&draft.settings, cfg.settings);
    fill_field(&draft.section, cfg.section);
    fill_field(&draft.room, cfg.room);
    fill_field(&draft.crypto, cfg.crypto);
    fill_field(&draft.keys_dir, cfg.keys_dir);
    draft.retry_discovery = cfg.retry_discovery;
    return draft;
  }
  Mads::EmbeddedBrokerConfig config() const {
    return {settings.data(), section.data(), room.data(), crypto.data(), keys_dir.data(), retry_discovery};
  }
};

// Read-only view of the broker's section in its settings file, re-read when
// the file (or which file/section) changes.
struct SettingsFileView {
  std::string path, section, error;
  std::filesystem::file_time_type mtime{};
  std::vector<std::pair<std::string, std::string>> keys;

  void refresh(const std::string& new_path, const std::string& new_section) {
    std::error_code ec;
    const auto new_mtime = std::filesystem::last_write_time(new_path, ec);
    if (new_path == path && new_section == section && new_mtime == mtime && !ec) {
      return;
    }
    path = new_path;
    section = new_section;
    mtime = new_mtime;
    keys.clear();
    error.clear();
    if (ec) {
      error = "cannot read " + path;
      return;
    }
    try {
      const auto table = toml::parse_file(path);
      const auto* broker_table = table[section].as_table();
      if (broker_table == nullptr) {
        error = "no [" + section + "] section: the broker uses its defaults";
        return;
      }
      for (const auto& [key, node] : *broker_table) {
        std::ostringstream value;
        node.visit([&](const auto& n) { value << n; });
        keys.emplace_back(std::string(key.str()), value.str());
      }
    } catch (const toml::parse_error& e) {
      error = std::string("parse error: ") + std::string(e.description());
    }
  }
};

struct BrokerPanelState {
  BrokerDraft draft;
  std::optional<Mads::EmbeddedBrokerConfig> draft_base;  // what `draft` was built from
  SettingsFileView settings_file;
};

std::string format_uptime(std::chrono::steady_clock::duration elapsed) {
  const long long total = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%02lld:%02lld:%02lld", total / 3600, (total / 60) % 60, total % 60);
  return buffer;
}

std::string broker_state_label(const EmbeddedBrokerHost& host) {
  if (host.paused()) return "paused";
  if (host.running()) return "running";
  if (!host.last_error().empty()) return "failed";
  // Started but no longer running: a settings worker died (see Broker::running()).
  return host.wanted() ? "failed" : "stopped";
}

std::string format_rate(float value) {
  static const char* kUnits[] = {"", "k", "M", "G"};
  int unit = 0;
  while (value >= 1000.0f && unit < 3) {
    value /= 1000.0f;
    ++unit;
  }
  char buffer[32];
  std::snprintf(buffer, sizeof(buffer), "%.1f %s", value, kUnits[unit]);
  return buffer;
}

void rate_row(const char* label, const char* unit, const std::vector<float>& history) {
  ImGui::TableNextRow();
  ImGui::TableSetColumnIndex(0);
  ImGui::TextUnformatted(label);
  ImGui::TableSetColumnIndex(1);
  const float last = history.empty() ? 0.0f : history.back();
  ImGui::Text("%s%s", format_rate(last).c_str(), unit);
  ImGui::TableSetColumnIndex(2);
  const float peak = history.empty() ? 1.0f : std::max(1.0f, *std::max_element(history.begin(), history.end()));
  float zero = 0.0f;
  ImGui::PlotLines((std::string("##") + label).c_str(), history.empty() ? &zero : history.data(),
                   history.empty() ? 1 : static_cast<int>(history.size()), 0, nullptr, 0.0f, peak * 1.1f,
                   ImVec2(-1.0f, 28.0f));
}

// Opens the broker's settings file in the mads-ini GUI editor, which detaches
// itself, so this returns right away.
bool open_settings_editor(const std::filesystem::path& exe_dir, const std::string& settings_path,
                          std::string* out_error) {
  const std::string prefix = DIRECTOR_CMD_PREFIX;
  std::filesystem::path editor = exe_dir / (prefix.empty() ? std::string("ini") : prefix + "-ini");
#if defined(_WIN32)
  editor += ".exe";
#endif
  std::error_code ec;
  if (!std::filesystem::exists(editor, ec)) {
    *out_error = "Settings editor not found: " + editor.string();
    return false;
  }
#if defined(_WIN32)
  // cmd.exe drops the outermost quotes: wrap the whole line in one more pair.
  const std::string command = "\"start \"\" \"" + editor.string() + "\" \"" + settings_path + "\"\"";
#else
  const auto quoted = [](const std::string& text) {
    std::string out = "'";
    for (char c : text) {
      out += (c == '\'') ? std::string("'\\''") : std::string(1, c);
    }
    return out + "'";
  };
  const std::string command = quoted(editor.string()) + " " + quoted(settings_path);
#endif
  if (std::system(command.c_str()) != 0) {
    *out_error = "Could not start " + editor.string();
    return false;
  }
  return true;
}

void draw_broker_panel(EmbeddedBrokerHost& host, BrokerPanelState& state, std::string& status_line,
                       ImFont* monospace_font, bool auto_scroll, const std::filesystem::path& exe_dir) {
  const Mads::Broker::Options options = host.options();
  const bool running = host.running();

  ImGui::TextUnformatted("Embedded broker");
  ImGui::SameLine();
  const std::string state_label = broker_state_label(host);
  ImGui::TextColored(running ? MadsGui::kOkColor : (state_label == "failed" ? MadsGui::kErrorColor
                                                                              : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)),
                     "[%s]", state_label.c_str());
  if (running) {
    ImGui::SameLine();
    ImGui::TextDisabled("uptime %s", format_uptime(std::chrono::steady_clock::now() - host.started_at()).c_str());
  }
  ImGui::Text("Settings: %s  [%s]", options.settings_path.c_str(), options.section.c_str());
  if (!host.last_error().empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, MadsGui::kErrorColor);
    ImGui::TextWrapped("%s", host.last_error().c_str());
    ImGui::PopStyleColor();
  }

  ImGui::BeginDisabled(running);
  if (ImGui::Button("Start")) {
    std::string error;
    status_line = host.start(&error) ? "Broker started." : error;
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(!running);
  if (ImGui::Button("Stop")) {
    host.stop();
    status_line = "Broker stopped.";
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Restart")) {
    std::string error;
    status_line = host.restart(&error) ? "Broker restarted." : error;
  }
  ImGui::SameLine();
  ImGui::BeginDisabled(!running);
  if (ImGui::Button(host.paused() ? "Resume" : "Pause", ImVec2(70.0f, 0.0f))) {
    if (host.paused()) {
      host.resume();
      status_line = "Broker resumed.";
    } else {
      host.pause();
      status_line = "Broker paused: messages are not forwarded.";
    }
  }
  ImGui::SameLine();
  if (ImGui::Button("Restart fleet")) {
    host.restart_fleet();
    status_line = "Restart sent to every remote-controlled agent.";
  }
  ImGui::EndDisabled();

  ImGui::Spacing();
  if (ImGui::CollapsingHeader("Options (director.toml [broker], this session only)", ImGuiTreeNodeFlags_DefaultOpen)) {
    if (!state.draft_base || *state.draft_base != host.config()) {
      state.draft = BrokerDraft::from(host.config());
      state.draft_base = host.config();
    }
    const float label_width = 130.0f;
    const auto field = [&](const char* label, TextField* text, const char* hint) {
      ImGui::AlignTextToFramePadding();
      ImGui::TextUnformatted(label);
      ImGui::SameLine(label_width);
      ImGui::SetNextItemWidth(-1.0f);
      ImGui::InputTextWithHint((std::string("##broker_") + label).c_str(), hint, text->data(), text->size());
    };
    field("settings", &state.draft.settings, "mads.ini next to director.toml, else <prefix>/etc/mads.ini");
    field("section", &state.draft.section, "broker");
    field("room", &state.draft.room, MADS_SERVICE_ROOM);
    field("crypto", &state.draft.crypto, "CURVE broker key name; empty for plain tcp");
    field("keys_dir", &state.draft.keys_dir, "<prefix>/etc");
    ImGui::Dummy(ImVec2(label_width - ImGui::GetStyle().ItemSpacing.x, 0.0f));
    ImGui::SameLine(label_width);
    ImGui::Checkbox("retry_discovery", &state.draft.retry_discovery);

    const Mads::EmbeddedBrokerConfig edited = state.draft.config();
    const bool dirty = edited != host.config();
    ImGui::BeginDisabled(!dirty);
    if (ImGui::Button("Apply (restarts broker)")) {
      host.set_config(edited);
      std::string error;
      status_line = host.restart(&error) ? "Broker restarted with the new options." : error;
    }
    ImGui::SameLine();
    if (ImGui::Button("Revert")) {
      state.draft_base.reset();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Copy TOML section")) {
      ImGui::SetClipboardText(Mads::embedded_broker_toml(edited).c_str());
      status_line = "[broker] section copied: paste it into director.toml to keep these options.";
    }
  }

  if (ImGui::CollapsingHeader("Endpoints and traffic", ImGuiTreeNodeFlags_DefaultOpen)) {
    if (ImGui::BeginTable("broker_endpoints", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
      for (const auto& [label, value] : host.endpoints()) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(label.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::TextUnformatted(value.c_str());
      }
      ImGui::EndTable();
    }
    if (ImGui::BeginTable("broker_rates", 3, ImGuiTableFlags_SizingStretchProp)) {
      ImGui::TableSetupColumn("what", ImGuiTableColumnFlags_WidthStretch, 0.3f);
      ImGui::TableSetupColumn("now", ImGuiTableColumnFlags_WidthStretch, 0.2f);
      ImGui::TableSetupColumn("history", ImGuiTableColumnFlags_WidthStretch, 0.5f);
      const auto& rates = host.rates();
      rate_row("From publishers", "msg/s", rates.msgs_in);
      rate_row("From publishers ", "B/s", rates.bytes_in);
      rate_row("To subscribers", "msg/s", rates.msgs_out);
      rate_row("To subscribers ", "B/s", rates.bytes_out);
      ImGui::EndTable();
    }
  }

  if (ImGui::CollapsingHeader("Settings file")) {
    state.settings_file.refresh(options.settings_path, options.section);
    ImGui::TextDisabled("[%s] in %s, read-only here; the broker reads it on (re)start.", options.section.c_str(),
                        options.settings_path.c_str());
    if (!state.settings_file.error.empty()) {
      ImGui::TextUnformatted(state.settings_file.error.c_str());
    } else if (ImGui::BeginTable("broker_settings_keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
      for (const auto& [key, value] : state.settings_file.keys) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(key.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::TextUnformatted(value.c_str());
      }
      ImGui::EndTable();
    }
    if (ImGui::Button("Edit settings file")) {
      std::string error;
      status_line = open_settings_editor(exe_dir, options.settings_path, &error)
                        ? "Settings editor opened; restart the broker to apply [" + options.section + "] changes."
                        : error;
    }
  }

  ImGui::Spacing();
  const std::deque<std::string> logs = host.logs();
  if (ImGui::Button("Copy Log")) {
    std::string text;
    for (const auto& line : logs) {
      text += strip_ansi_sequences(line);
      text.push_back('\n');
    }
    ImGui::SetClipboardText(text.c_str());
    status_line = "Log copied to clipboard.";
  }
  ImGui::BeginChild("broker_log", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
  if (monospace_font != nullptr) {
    ImGui::PushFont(monospace_font, 0.0f);
  }
  AnsiStyleState ansi_state;
  for (const auto& line : logs) {
    render_ansi_line(line, &ansi_state);
  }
  if (monospace_font != nullptr) {
    ImGui::PopFont();
  }
  if (auto_scroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f) {
    ImGui::SetScrollHereY(1.0f);
  }
  ImGui::EndChild();
}

}  // namespace

int GuiApp::run(ProcessManager* manager, const std::string& executable_path, std::string config_path,
                const std::string& initial_status) {
  if (!glfwInit()) {
    return 1;
  }

  const char* glsl_version = MadsGui::setup_gl_hints();

  GLFWwindow* window = glfwCreateWindow(MadsGui::kWindowWidth, MadsGui::kWindowHeight, "MADS Director", nullptr, nullptr);
  if (window == nullptr) {
    glfwTerminate();
    return 1;
  }

  glfwMakeContextCurrent(window);
  glfwSwapInterval(1);

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  (void)io;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

  MadsGui::apply_style();

  ImGui_ImplGlfw_InitForOpenGL(window, true);
  ImGui_ImplOpenGL3_Init(glsl_version);

  ImFont* monospace_font = MadsGui::load_monospace_font(15.0f);

  // Load logo from ../share/images/logo_white.png relative to the executable location,
  // falling back to the source tree when running from the build tree.
  const std::filesystem::path exe_dir = executable_directory(executable_path);
  MadsGui::Texture logo = MadsGui::load_logo(
      exe_dir.empty() ? std::filesystem::path() : (exe_dir / ".." / "share" / "images").lexically_normal());

  std::size_t selected = 0;
  std::string status_line = initial_status;
  std::vector<std::string> send_buffers;
  std::vector<int> tty_modes;
  bool auto_scroll = true;
  bool shutdown_notice_shown = false;
  bool broker_selected = false;  // the embedded broker's row, not a process
  BrokerPanelState broker_panel;

  // Reloads config_path into the manager (used by "Reload file" and after
  // "Create template"); reports the outcome in the status line.
  auto reload_config = [&]() {
    std::string error;
    std::vector<std::string> warnings;
    const auto reloaded_config = Mads::load_director_config(config_path, &error, &warnings);
    if (!reloaded_config.has_value()) {
      status_line = "Reload failed: " + error;
      return false;
    }
    if (!manager->reload(*reloaded_config, &error)) {
      status_line = "Reload failed: " + error;
      return false;
    }
    selected = clamp_selected(manager, selected);
    // Process count may have changed mid-frame; keep the per-process vectors in sync.
    send_buffers.resize(manager->process_count());
    tty_modes.resize(manager->process_count(), 0);
    status_line = "Configuration reloaded.";
    if (!warnings.empty()) {
      status_line = "Configuration reloaded (" + std::to_string(warnings.size()) + " warning" +
                    (warnings.size() == 1 ? "" : "s") + ": " + warnings.front() + ")";
    }
    return true;
  };

  while (!glfwWindowShouldClose(window)) {
    glfwPollEvents();
    if (glfwWindowShouldClose(window) && !shutdown_notice_shown) {
      status_line = "Waiting for all processes to exit before closing Director";
      shutdown_notice_shown = true;
    }

    manager->tick();
    manager->launch_ready_processes();
    selected = clamp_selected(manager, selected);
    EmbeddedBrokerHost* broker = manager->embedded_broker();
    if (broker == nullptr) {
      broker_selected = false;
    } else if (manager->process_count() == 0) {
      broker_selected = true;
    }

    if (send_buffers.size() != manager->process_count()) {
      send_buffers.resize(manager->process_count());
    }
    if (tty_modes.size() != manager->process_count()) {
      tty_modes.resize(manager->process_count(), 0);
    }

    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
    ImGui::Begin("director", nullptr, MadsGui::kMainWindowFlags);

    const float footer_height = MadsGui::status_footer_height();
    ImGui::BeginChild("main_content", ImVec2(0.0f, -footer_height), false);

    // Minimum height = available height, so the column divider reaches the footer even when the
    // left column is short (e.g. no processes loaded).
    if (ImGui::BeginTable("main_split", 2, ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
      ImGui::TableSetupColumn("processes", ImGuiTableColumnFlags_WidthStretch, 0.3f);
      ImGui::TableSetupColumn("details", ImGuiTableColumnFlags_WidthStretch, 0.7f);
      ImGui::TableNextColumn();

      ImGui::TextUnformatted("Processes");
      ImGui::SameLine();
      if (ImGui::Button("Reload file")) {
        reload_config();
      }
      ImGui::SameLine();
      if (ImGui::Button("Create template")) {
        std::error_code ec;
        std::filesystem::path default_folder = std::filesystem::absolute(config_path, ec).parent_path();
        if (ec || default_folder.empty()) {
          default_folder = std::filesystem::current_path(ec);
        }
        const auto chosen = pfd::select_folder("Choose a folder for director.toml", default_folder.string()).result();
        if (!chosen.empty()) {
          const std::filesystem::path target = std::filesystem::path(chosen) / "director.toml";
          bool proceed = true;
          if (std::filesystem::exists(target, ec)) {
            proceed = pfd::message("Overwrite?", target.string() + " already exists. Overwrite it?",
                                   pfd::choice::yes_no, pfd::icon::question)
                          .result() == pfd::button::yes;
          }
          if (!proceed) {
            status_line = "Template not written.";
          } else {
            std::string error;
            if (write_example_config(target, true, &error)) {
              config_path = target.string();
              if (reload_config()) {
                status_line = "Template saved to " + target.string() + " and loaded.";
              }
            } else {
              status_line = "Template not saved: " + error;
            }
          }
        }
      }
      ImGui::Separator();

      if (manager->process_count() == 0 && broker == nullptr) {
        ImGui::TextDisabled("No processes loaded.");
        ImGui::TextWrapped("Use \"Create template\" to save and load an example director.toml.");
      }

      if (ImGui::BeginTable("process_table", 2,
                            ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableSetupColumn("Process", ImGuiTableColumnFlags_WidthStretch, 0.68f);
        ImGui::TableSetupColumn("CPU", ImGuiTableColumnFlags_WidthStretch, 0.32f);

        if (broker != nullptr) {
          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0);
          if (broker->running()) {
            ImGui::PushStyleColor(ImGuiCol_Text, kActiveProcessColor);
          }
          if (ImGui::Selectable("broker  [embedded]", broker_selected)) {
            broker_selected = true;
          }
          if (broker->running()) {
            ImGui::PopStyleColor();
          }
          ImGui::TextDisabled("%s", broker_state_label(*broker).c_str());
          ImGui::TableSetColumnIndex(1);
          const auto& msgs_in = broker->rates().msgs_in;
          float zero = 0.0f;
          const float peak =
              msgs_in.empty() ? 1.0f : std::max(1.0f, *std::max_element(msgs_in.begin(), msgs_in.end()));
          ImGui::PlotLines("##broker_sparkline", msgs_in.empty() ? &zero : msgs_in.data(),
                           msgs_in.empty() ? 1 : static_cast<int>(msgs_in.size()), 0, nullptr, 0.0f, peak * 1.1f,
                           ImVec2(-1.0f, 36.0f));
          ImGui::Text("%s msg/s", format_rate(msgs_in.empty() ? 0.0f : msgs_in.back()).c_str());
        }

        for (std::size_t i = 0; i < manager->process_count(); ++i) {
          const auto* view = manager->process_at(i);
          if (view == nullptr) {
            continue;
          }

          ImGui::TableNextRow();
          ImGui::TableSetColumnIndex(0);
          const bool is_selected = !broker_selected && (i == selected);
          const std::string label = process_list_label(*view);
          if (view->running) {
            ImGui::PushStyleColor(ImGuiCol_Text, kActiveProcessColor);
          }
          if (ImGui::Selectable(label.c_str(), is_selected)) {
            selected = i;
            broker_selected = false;
          }
          if (view->running) {
            ImGui::PopStyleColor();
          }
          ImGui::TextDisabled("%s", runtime_label(*view).c_str());

          ImGui::TableSetColumnIndex(1);
          ImGui::PushID(static_cast<int>(i));
          const float max_cpu = std::max(100.0f, static_cast<float>(view->cpu_count) * 100.0f);
          if (view->cpu_percent_per_core_history.empty()) {
            float zero = 0.0f;
            ImGui::PlotLines("##cpu_sparkline", &zero, 1, 0, nullptr, 0.0f, max_cpu, ImVec2(-1.0f, 36.0f));
          } else {
            ImGui::PlotLines("##cpu_sparkline", view->cpu_percent_per_core_history.data(),
                             static_cast<int>(view->cpu_percent_per_core_history.size()), 0, nullptr, 0.0f, max_cpu,
                             ImVec2(-1.0f, 36.0f));
          }
          ImGui::Text("%.1f%%/core", view->cpu_percent_per_core);
          ImGui::PopID();
        }
        ImGui::EndTable();
      }

      ImGui::TableNextColumn();

      const auto* view = broker_selected ? nullptr : manager->process_at(selected);
      if (broker_selected) {
        draw_broker_panel(*broker, broker_panel, status_line, monospace_font, auto_scroll, exe_dir);
      } else if (view != nullptr) {
        ImGui::Text("Selected: %s", view->name.c_str());
        ImGui::Text("State: %s", runtime_label(*view).c_str());
        ImGui::Text("Enabled: %s", view->enabled ? "true" : "false");
        ImGui::Text("Threads: %u", view->thread_count);
        ImGui::Text("Memory: %s", format_bytes(view->ram_bytes).c_str());
        ImGui::Text("CPU/Core: %.1f%%", view->cpu_percent_per_core);
        std::array<char, 4096> command_buffer{};
        const std::size_t command_copy = std::min(view->command.size(), command_buffer.size() - 1);
        view->command.copy(command_buffer.data(), command_copy);
        command_buffer[command_copy] = '\0';

        ImGui::TextUnformatted("Command");
        ImGui::SetNextItemWidth(-120.0f);
        if (monospace_font != nullptr) {
          ImGui::PushFont(monospace_font, 0.0f);
        }
        ImGui::InputText("##selected_command", command_buffer.data(), command_buffer.size(),
                         ImGuiInputTextFlags_ReadOnly);
        if (monospace_font != nullptr) {
          ImGui::PopFont();
        }
        ImGui::SameLine();
        if (ImGui::Button("Copy Command")) {
          ImGui::SetClipboardText(view->command.c_str());
          status_line = "Command copied to clipboard.";
        }
        ImGui::Spacing();

        if (!view->enabled) {
          ImGui::TextUnformatted("Autostart is disabled (enabled=false). You can still start it manually.");
        }
        if (ImGui::Button("Start")) {
          std::string error;
          status_line = manager->start_process(selected, &error) ? "Process started." : error;
        }
        ImGui::SameLine();
        if (ImGui::Button("Stop")) {
          std::string error;
          status_line = manager->stop_process(selected, &error) ? "Process stopped." : error;
        }
        ImGui::SameLine();
        if (ImGui::Button("Restart")) {
          std::string error;
          status_line = manager->restart_process(selected, &error) ? "Process restarted." : error;
        }
        ImGui::SameLine();
#ifdef _WIN32
        ImGui::BeginDisabled();
        ImGui::Button("Send SIGINFO");
        ImGui::EndDisabled();
#else
        if (ImGui::Button("Send SIGINFO")) {
          std::string error;
          status_line = manager->send_siginfo(selected, &error) ? "SIGINFO sent." : error;
        }
#endif

        if (view->tty) {
          ImGui::Spacing();
          ImGui::TextUnformatted("TTY Interaction");

          ImGui::RadioButton("Use send input box", &tty_modes[selected], 0);
          ImGui::SameLine();
          ImGui::RadioButton("Attach to running process", &tty_modes[selected], 1);

          if (tty_modes[selected] == 1) {
            ImGui::TextUnformatted("Open a new terminal and attach it to this running process.");
            if (ImGui::Button("Open Attached Terminal")) {
              std::string error;
              status_line = manager->open_external_attach(selected, executable_path, &error)
                                ? "Opening attached terminal..."
                                : error;
            }
          }
        }

        if (!view->tty || tty_modes[selected] == 0) {
          ImGui::Spacing();
          ImGui::TextUnformatted("Send Input");

          std::array<char, 1024> input_buffer{};
          const std::string& current = send_buffers[selected];
          const std::size_t copy_size = std::min(current.size(), input_buffer.size() - 1);
          current.copy(input_buffer.data(), copy_size);
          input_buffer[copy_size] = '\0';

          if (ImGui::InputText("##send_input", input_buffer.data(), input_buffer.size())) {
            send_buffers[selected] = input_buffer.data();
          }

          ImGui::SameLine();
          if (ImGui::Button("Send")) {
            std::string error;
            std::string payload = send_buffers[selected];
#ifdef _WIN32
            if (!view->tty) {
              payload += "\n";
            }
#else
            payload += "\n";
#endif
            status_line = manager->send_input(selected, payload, &error) ? "Input sent." : error;
          }
        }

        ImGui::Spacing();
        ImGui::Checkbox("Auto-scroll logs", &auto_scroll);
        if (ImGui::BeginTabBar("logs_tabs")) {
          if (ImGui::BeginTabItem("Colorized")) {
            ImGui::BeginChild("logs_color", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
            if (monospace_font != nullptr) {
              ImGui::PushFont(monospace_font, 0.0f);
            }
            AnsiStyleState ansi_state;
            for (const auto& line : view->logs) {
              render_ansi_line(line, &ansi_state);
            }
            if (!view->live_line.empty()) {
              render_ansi_line(view->live_line, &ansi_state);
            }
            if (monospace_font != nullptr) {
              ImGui::PopFont();
            }
            if (auto_scroll && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f) {
              ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
          }

          if (ImGui::BeginTabItem("Selectable / Copyable")) {
            std::string plain_log = compose_plain_log_text(*view);
            std::vector<char> plain_buffer(plain_log.begin(), plain_log.end());
            plain_buffer.push_back('\0');

            if (ImGui::Button("Copy Log")) {
              ImGui::SetClipboardText(plain_log.c_str());
              status_line = "Log copied to clipboard.";
            }
            ImGui::Separator();
            ImGui::BeginChild("logs_plain_container", ImVec2(0.0f, 0.0f), false);
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            if (monospace_font != nullptr) {
              ImGui::PushFont(monospace_font, 0.0f);
            }
            ImGui::InputTextMultiline("##plain_log", plain_buffer.data(), plain_buffer.size(), avail,
                                      ImGuiInputTextFlags_ReadOnly | ImGuiInputTextFlags_AllowTabInput);
            if (monospace_font != nullptr) {
              ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::EndTabItem();
          }
          ImGui::EndTabBar();
        }
      }

      ImGui::EndTable();
    }
    ImGui::EndChild();

    const auto* selected_view = manager->process_at(selected);
    const std::string command_text =
        broker_selected ? "embedded broker, settings " + broker->options().settings_path
        : (selected_view == nullptr || selected_view->command.empty()) ? std::string("<none>")
                                                                        : selected_view->command;
    MadsGui::draw_status_footer(logo, "Status: " + (status_line.empty() ? std::string("ready") : status_line),
                                "Command: " + command_text);

    ImGui::End();

    ImGui::Render();
    int display_width = 0;
    int display_height = 0;
    glfwGetFramebufferSize(window, &display_width, &display_height);
    glViewport(0, 0, display_width, display_height);
    glClearColor(MadsGui::kClearColor.x, MadsGui::kClearColor.y, MadsGui::kClearColor.z, MadsGui::kClearColor.w);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    glfwSwapBuffers(window);
  }

  manager->stop_all();

  MadsGui::free_texture(logo);

  ImGui_ImplOpenGL3_Shutdown();
  ImGui_ImplGlfw_Shutdown();
  ImGui::DestroyContext();

  glfwDestroyWindow(window);
  glfwTerminate();
  return 0;
}
