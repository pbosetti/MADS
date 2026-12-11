
# NAME

**mads-up** - Headless, scriptable executor for a `director.toml` process plan

# SYNOPSIS

**mads-up**
  [**\-f, \-\-file** *path*]
  [**\-\-until-exit** *name*]
  [**\-\-timeout** *duration*]
  [**\-\-grace** *duration*]
  [**\-\-max-restarts** *n*]
  [**\-\-base-instance-id** *n*]
  [**\-\-no-shell**]
  [**\-\-dry-run**]
  [**\-q, \-\-quiet**]
  [**\-v, \-\-version**]
  [**\-h, \-\-help**]

# DESCRIPTION

**mads-up** is a headless executor for `director.toml`, the process-plan format already used by
the bundled **mads-director** GUI (built from `src/gui/director`). The format is shared with that GUI and parsed by the same MadsCore code. It is not a new
compose format: develop and tune an agent set interactively in the Director GUI, commit the resulting
`director.toml`, then run that exact same file unattended in CI, on an edge box, or under `systemd`
(`Type=simple`) with **mads-up**.

**mads-up** parses and validates `director.toml` itself (no dependency on the Director GUI or its GLFW
build requirement), expands `scale` into numbered instances and `${PWD}`/`${ID}` templating in `command`
(with `${ID}` offset by the section's `base_instance_id`, as Director does), and orders startup so every
process named in another process's `after` key starts (and, if it declares a `ready` probe, becomes
ready) before its dependents. Startup order and validation is available without
spawning anything via **\-\-dry-run**.

Processes are started via a shell by default (matching Director's own behaviour: `$SHELL -lc "<command>"`
on POSIX, `cmd.exe /S /C "<command>"` on Windows); **\-\-no-shell** tokenizes `command` and execs it
directly instead. Each process's stdout/stderr is captured and multiplexed to this process's own
stdout/stderr, prefixed with `[name]`, unless **\-\-quiet** is given.

**mads-up** is foreground-only by design: there is no daemonization, no PID file, and no `mads down`.
**SIGINT**/**SIGTERM** tear down every managed process (in reverse start order) and this process then
exits -- exactly what `systemd Type=simple`, Docker, and CI runners expect.

## Scaling and instance IDs

`scale = N` expands a process section into *N* instances named `base[1]` .. `base[N]` (the bare section
name when `N` is 1), and `${ID}` in `command` expands to that instance's index. By default the index is
0-based, so `scale = 3` yields `${ID}` 0, 1, 2. The optional `base_instance_id = <int >= 0>` key (default
`0`) shifts that numbering:

```toml
[perf_assess]
command = 'mads-perf_assess -p10 -id="perf_assess_${ID}"'
base_instance_id = 10
scale = 3
```

expands `${ID}` to 10, 11 and 12. It offsets `${ID}` only: the instance *names* stay `perf_assess[1]`,
`perf_assess[2]`, `perf_assess[3]`, so `after` targets and the `[name]` output prefixes are unaffected.
This is Director's own key and behaviour (added in `mads_director` v2.4.2), not a **mads-up** extension --
the same file scales identically in the GUI and here. A negative value is rejected at load time.

## The embedded broker

A `[broker]` section **without** a `command` key is not a process: **mads-up** (like **mads-director**)
runs the MADS broker inside its own process instead of launching **mads-broker**. It is started before
any process and stopped after all of them, its log lines are prefixed with `[broker]`, and
`after = "broker"` still names it. All of its keys are optional, so an empty section is enough:

```toml
[broker]                 # all keys optional:
settings = "mads.ini"    # default: mads.ini next to director.toml, else <prefix>/etc/mads.ini
section = "broker"       # settings section with the broker's own keys
room = "mads"            # service-discovery room
crypto = "broker"        # CURVE broker key name; default: plain tcp
keys_dir = "keys"        # CURVE keys directory; default: <prefix>/etc
retry_discovery = false  # keep retrying UDP discovery when the network is not up yet
```

Relative `settings` and `keys_dir` paths resolve against the directory of `director.toml`. The
broker's ports and other own keys come from its section of the settings file, as for **mads-broker**.
A `[broker]` section *with* a `command` is an ordinary process, as before. With **\-\-quiet**, only
the broker's errors are printed; **\-\-dry-run** lists the embedded broker first.

An embedded broker is convenient for a self-contained plan, but it is never relaunched, and a crash in it
ends **mads-up** with it. For unattended runs prefer the broker as a process that can be relaunched:

```toml
[broker]
command = "mads broker"
relaunch = true
```

## The ready key

Beyond the schema Director already defines (`command`, `after`, `workdir`, `enabled`, `scale`,
`base_instance_id`, `relaunch`, `tty`), **mads-up** adds one new, optional, per-process key:

```toml
ready = "broker" | "broker:<uri>" | "port:<n>" | "log:<regex>" | "delay:<duration>"
```

It gates starting a process's dependents on an actual readiness signal instead of a fixed sleep:

- **`broker`** / **`broker:<uri>`** -- probes a MADS broker's settings endpoint (default
  `tcp://localhost:9092` if no URI is given) until it answers. Against an encrypted broker, pass
  **\-\-crypto** to **mads-up** itself (see *Encrypted fleets* below); the probe is a real client, so
  it needs the same credentials any agent does.
- **`port:<n>`** -- probes local TCP port *n* until something accepts a connection.
- **`log:<regex>`** -- waits until a line matching *regex* appears on the process's stdout or stderr.
- **`delay:<duration>`** -- waits a fixed duration (e.g. `500ms`, `2s`, `1.5s`, `3m`; a bare number means
  seconds), unconditionally.

`ready` is parsed and validated by the same MadsCore code the Director GUI uses, so a `director.toml`
carrying it loads fine in the GUI too (which simply does not wait on it).

## Encrypted fleets

`ready = "broker"` is the only part of **mads-up** that talks to the broker itself -- every managed
process carries its own `--crypto` flags inside its `command` string, exactly as if you had started it
by hand. That one probe needs credentials of its own, given as flags on **mads-up**:

```sh
mads up --crypto --keys_dir /etc/mads/keys
```

**\-\-crypto** takes no argument here and applies to every `ready = "broker"` probe in the plan; the key
files follow the same convention as every other **mads-*** executable (`<key_client>.key` and
`.pub` for this probe's own identity, `<key_broker>.pub` for the broker it encrypts toward). They are
deliberately *not* `director.toml` keys: the plan format is shared with Director's GUI, where
every top-level table other than `[director]` (and an embedded `[broker]`) is read as a process definition,
and a per-process key would be repeated on every process that gates on the broker. An embedded broker's
own `crypto` key does not cover the probes either: pass **\-\-crypto** as well.

The encryption mode has to match the broker's, and a mismatch is indistinguishable from a broker that
never started -- a CURVE-secured broker drops a plain peer during the ZMTP handshake, and a plain broker
drops an encrypted one, in both cases before a single frame is exchanged. **mads-up** therefore names
encryption as a possible cause whenever a broker probe times out:

```
mads up: process 'broker' did not become ready in time
  (probed tcp://localhost:9092 in the clear; pass --crypto if the broker runs with CURVE encryption)
```

**\-\-dry-run** marks which probes will run encrypted, so the mode is visible before anything starts:

```
    ready   : broker:tcp://localhost:9092 (CURVE)
```

## Teardown and relaunch

On stop (SIGINT/SIGTERM, **\-\-until-exit**'s target exiting, **\-\-timeout** elapsing, or a
non-`relaunch` process dying with a non-zero exit code), every running process is sent SIGTERM (POSIX) or
`CTRL_BREAK_EVENT` (Windows) in reverse start order, given **\-\-grace** to exit on its own, then SIGKILL
(POSIX) / forcefully terminated (Windows) if it hasn't. Processes are started in their own process group
so descendants (things the managed process itself forks) are torn down too, not just the immediate child.

A process with `relaunch = true` is restarted automatically on a non-zero exit, with exponential backoff
starting at 100ms and capped at 30s (reset once a restarted process has stayed up for a while); pass
**\-\-max-restarts** to give up after a fixed number of attempts instead of retrying forever.

# OPTIONS

**\-f**, **\-\-file** *path*
:  Path to the `director.toml` to run. Defaults to `director.toml` in the current directory.

**\-\-until-exit** *name*
:  Run until the named process exits, then tear everything else down and exit with that process's own
   exit code. The typical CI shape: bring up a broker and a pipeline, run a test agent, exit.

**\-\-timeout** *duration*
:  Hard cap on the whole run (startup and steady state), e.g. `30s`, `5m`. If it elapses, **mads-up**
   tears everything down and exits non-zero.

**\-\-grace** *duration*
:  How long to wait after SIGTERM before escalating to SIGKILL during teardown. Default `5s`.

**\-\-max-restarts** *n*
:  Give up relaunching a `relaunch = true` process after *n* attempts (it stays stopped; the rest of the
   plan keeps running). Default: unlimited (the exponential backoff already bounds CPU usage).

**\-\-base-instance-id** *n*
:  Override every section's `base_instance_id`, so `${ID}` numbering starts at *n*. Applies to the whole
   plan, including sections that set the key themselves, and shifts only `${ID}` -- the `base[N]`
   instance names stay 1-based, exactly as when the value comes from the file. A scaled process stays
   contiguous from the new base, so `scale = 3` with **\-\-base-instance-id** `100` expands `${ID}` to
   100, 101 and 102.

   Omitting the option is not the same as passing `0`: with no option each section keeps whatever it
   declares (defaulting to 0), whereas `\-\-base-instance-id 0` renumbers sections that ask for a
   non-zero base back down to 0. Must be >= 0, on the same terms as the file's own key.

   Its purpose is running one `director.toml` across several machines with disjoint `${ID}` ranges,
   without editing the file per host. Pair it with **\-\-dry-run** to see the resolved numbering
   before anything starts. Note that a negative value has to be written as
   `\-\-base-instance-id=-1`, since a bare `-1` parses as an option.

**\-\-no-shell**
:  Tokenize each process's `command` and exec it directly instead of shelling out. Use this when a
   command must not be shell-interpreted (no globbing, no `$VAR` expansion, no `;`/`&&` chaining).

**\-\-crypto**
:  Speak CURVE in every `ready = "broker"` probe. Pass this whenever the broker in the plan runs with
   `--crypto`, and leave it off when it does not -- either mismatch makes a healthy broker look absent.
   Affects nothing else: managed processes carry their own encryption flags in their `command`.

**\-\-keys_dir** *dir*
:  Directory to look for the probe's CURVE key files in. Default: `<exec_dir>/../etc`, same as every
   other **mads-*** executable's `--keys_dir`.

**\-\-key_broker** *name*
:  Base name (without `.pub`) of the broker/server CURVE public key file. Default `broker`.

**\-\-key_client** *name*
:  Base name (without `.key`/`.pub`) of the probe's own CURVE keypair. Default `client`.

**\-\-dry-run**
:  Print the fully expanded plan (templates resolved, `scale` expanded, start order, `ready` probes,
   and whether each broker probe runs encrypted) and exit without spawning anything.

**\-q**, **\-\-quiet**
:  Suppress the multiplexed `[name]` stdout/stderr passthrough from managed processes.

**\-v**, **\-\-version**
:  Show version information.

**\-h**, **\-\-help**
:  Show summary of options.

# EXIT STATUS

**0** on a clean stop (SIGINT/SIGTERM, or **\-\-until-exit**'s target exiting with code 0). Otherwise the
exit code is non-zero: the propagated exit code of the **\-\-until-exit** target when it is itself
non-zero, the exit code of a non-`relaunch` process that died unexpectedly, or **1** for a `director.toml`
that failed to load/validate, a process that failed to start, a `ready` probe that never succeeded, or
**\-\-timeout** elapsing.

# EXAMPLES

Bring up everything described in `director.toml` and run until Ctrl-C:

```
mads-up
```

CI shape: bring up the plan, run until the `smoke-test` process exits, propagate its exit code:

```
mads-up --until-exit smoke-test --timeout 2m
```

Run a broker and its agents from one file, with no separate **mads-broker**:

```toml
[broker]

[logger]
command = "mads logger"
after = "broker"
```

Sanity-check a plan without starting anything:

```
mads-up --dry-run -f deploy/director.toml
```

# BUGS

The upstream bug tracker can be found at https://github.com/pbosetti/MADS/issues.

# SEE ALSO

**mads**(1)

# FILES

**director.toml**: the process plan, in the same format used by the bundled `mads-director` GUI and
parsed by the same MadsCore code, plus the additive `ready` key and the embedded `[broker]` described
above.

# AUTHOR

**mads-up** was written by Paolo Bosetti <paolo.bosetti@unitn.it>.

# LICENSE

https://www.apache.org/licenses/LICENSE-2.0
