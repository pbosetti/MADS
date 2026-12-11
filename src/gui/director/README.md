# mads-director

`director` is a simple C++20 process supervisor with a Dear ImGui desktop UI for launching and controlling multiple processes from a TOML file.

## Features

- TOML-driven process definitions
- Optional global `[director]` settings
- Optional embedded MADS broker: a `[broker]` section without `command` (see below)
- Required field per process section: `command` (the section name is the process name)
  - command template variables:
    - `${PWD}`: resolved working directory for the process instance
    - `${ID}`: process instance index (0-based)
- Optional fields:
  - `after = "process_name"`: start this process only after another process has started
  - `workdir = "path"`: run process in this working directory. Relative paths are resolved against the directory containing the `director.toml` file, which is also the default when omitted.
  - `enabled = <bool>`: disable auto-start when `false` (manual start from UI is still allowed; default: `true`)
  - `scale = <int>`: spawn N instances of this process
  - `relaunch = <bool>`: auto-restart on non-zero exit
  - `tty = <bool>`: run child under PTY and allow interactive `attach`/`detach`
  - `base_instance_id = <int>`: set the starting index for scaled process instance IDs (default: 0)
- If a process working directory contains `.venv`, it is exposed to launched Python commands.
- Interactive UI:
  - select process
  - start, stop, restart
  - for `tty=true`, choose either:
    - send input from GUI
    - open a new terminal window attached to the running process
  - send stdin input to non-tty processes
  - view buffered output logs per process with ANSI color support

## Build

Built as part of MADS when `MADS_ENABLE_GUI=ON` (the default; see the top-level
`COMPILE.md`). The GUI dependencies (GLFW, Dear ImGui) are shared with the
other GUI app under `src/gui` and fetched at configure time.

```bash
cmake -Bbuild -GNinja
cmake --build build --target mads-director
```

## Run

```bash
mads-director director.toml   # or: -c/--config <file>
```

Show built-in example TOML:

```bash
mads-director
# or
mads-director --example
```

Internal attach client mode (used by GUI): `--attach-socket <path>`

The executable is named like the other MADS apps (`mads-director`, following
`MADS_EXECUTABLE_PREFIX`). `director.toml` is parsed by MadsCore
(`src/director_config.hpp`), the same parser used by `mads up`.

## Config format

Optional global settings:

```toml
[director]
terminal = "gnome-terminal" # optional: terminal executable for detached attach windows (recommended on Linux)
sample_rate = 2.0 # optional: process metrics sampling period in seconds (fractions allowed)
```

Use one top-level section per process. The section name is the process name:

```toml
[api]
command = "./my-service --port 9000 --wd=${PWD} --id=${ID}"
after = "db"
workdir = "services/api"
enabled = true
scale = 2
relaunch = true
tty = false
```

Scaled processes are named as `name[1]`, `name[2]`, etc.

### Embedded broker

A `[broker]` section **without** `command` is not a process: the director runs
the MADS broker (`Mads::Broker`) inside its own process. It starts when the
file is loaded, before any process, and stops after all of them;
`after = "broker"` works as for a process. Every key is optional:

```toml
[broker]                 # an empty section runs the broker with its defaults
settings = "mads.ini"    # default: mads.ini next to director.toml, else <prefix>/etc/mads.ini
section = "broker"       # settings section with the broker's own keys
room = "mads"            # service-discovery room
crypto = "broker"        # CURVE broker key name; default: plain tcp
keys_dir = "keys"        # CURVE keys directory; default: <prefix>/etc
retry_discovery = false  # keep retrying UDP discovery when the network is not up yet
```

Relative paths resolve against the directory of `director.toml`. A `[broker]`
section *with* `command` (e.g. `command = "mads broker"`) is an ordinary
process, as before, and remains the recommended setup (it is what **Create
template** writes): with `relaunch = true` a failed broker is restarted,
while an embedded one is never relaunched and a crash in it ends the
director too.

The broker is the first row of the process list. Its panel has:

- **Start / Stop / Restart**, **Pause/Resume** (stop forwarding messages) and
  **Restart fleet** (every agent with remote control enabled restarts and
  fetches its settings again);
- the options above, editable for this session: **Apply** restarts the broker
  with them, and **Copy TOML section** copies the matching `[broker]` section
  to paste into `director.toml`;
- the endpoints the broker bound, and its message and byte rates;
- its section of the settings file, read-only, with **Edit settings file** to
  open it in `mads-ini` (changes apply when the broker restarts);
- the broker's log.

**Reload file** restarts the broker only when its section in `director.toml`
changed. `mads up` runs the same embedded broker headless.

Scaling behavior:
- `scale = 1` (default): a single process entry is created with the section name (for example `api`)
- `scale = N` (`N > 1`): `N` entries are created (`api[1]` ... `api[N]`)
- if a process has `after = "db"` and `db` is scaled, each dependent instance waits for all `db[...]` instances to be running

Interactive external terminal attach is currently implemented for POSIX terminals (macOS/Linux).

On Linux, setting `[director].terminal = "gnome-terminal"` is recommended.
