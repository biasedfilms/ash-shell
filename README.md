# Ash

Ash is a minimal UNIX shell written in C17, with native process execution,
job control, and a terminal line editor. The executable is named **ash-shell**.

[Download the recorded terminal session](docs/demo.cast) and replay it with
`asciinema play docs/demo.cast`. The recording comes from an interactive
Ash process in a PTY.

## Install and run

Build with GNU Make and a C17 compiler. Ash has no third-party runtime dependencies.

~~~sh
make
./ash-shell
./ash-shell -c 'printf "%s\n" beta alpha | sort'
./ash-shell examples/session.ash
./ash-shell --no-rc
~~~

Install under `~/.local` to keep Ash in your home directory.

~~~sh
make install PREFIX="$HOME/.local"
"$HOME/.local/bin/ash-shell"
man -M "$HOME/.local/share/man" ash-shell
~~~

Add `~/.local/bin` to your `PATH` to run `ash-shell` by name. You can also
read the [manual source](docs/ash-shell.1) from the checkout.

To remove the executable and manual, use the same prefix you installed to.

~~~sh
make uninstall PREFIX="$HOME/.local"
~~~

## Language and jobs

- Quote arguments with single or double quotes and escape characters with a
  backslash. Use `$NAME`, `${NAME}`, `$?`, `$!`, `$$`, `$#`, and positional
  parameters. Assign shell variables directly and use `export` to pass them to
  child processes.
- Combine commands with newlines, `;`, `&&`, `||`, `|`, and `&`. Pipelines
  return the last stage's status. Redirections apply from left to right.
- Redirect with `<`, `>`, `>>`, `<>`, `<&`, or `>&`. Use descriptors 0 through 9
  and a `-` duplication operand to close a descriptor.
- Use `jobs`, `fg %1`, `bg %1`, and `wait` to work with background and suspended
  jobs. Ctrl+C and Ctrl+Z target the foreground process group.
- Use Tab for completion, the arrow keys to edit or recall commands, Ctrl+R
  for reverse search, and Ctrl+D on an empty prompt to leave. The editor
  supports UTF-8 display widths, combining marks, bracketed paste, and wrapped
  input. `TERM=dumb` uses the terminal's canonical input mode.

Ash implements its own shell-language subset. Functions, loops, conditionals,
command and arithmetic substitution, grouped commands, here-documents,
parameter operators, and `$@` or `$*` list expansion are outside that subset.
Unquoted parameter expansions split on spaces, tabs, and newlines. Custom
`IFS` rules are outside the subset. An executable script needs an OS-recognized
shebang or an explicit `ash-shell script` invocation.

Ash is a general-purpose shell. Commands and startup files run with your
account's permissions. Use an OS sandbox when running untrusted code.

## Configuration

Ash reads `~/.config/ash-shell/ashrc` at interactive startup. Set
`XDG_CONFIG_HOME` to an absolute directory to select another location.
`--no-rc` skips the startup file. Copy [the example](examples/ashrc) to start.

| Setting | Default | Behavior |
| --- | --- | --- |
| `ASH_PROMPT` | `%d%g > ` | `%d` shows the directory, `%g` adds the Git branch when enabled, `%?` shows the last status, and `%%` inserts `%`. |
| `ASH_PROMPT2` | `> ` | Prompt for a continued input line. |
| `ASH_GIT` | off | Set to `1` to read local Git HEAD metadata. |
| `ASH_COLOR` | on | Set to `off` for plain prompts. `NO_COLOR` also disables color. |
| `ASH_HISTORY_SIZE` | `1000` | Keep 0 to 10,000 entries within a 16 MiB session budget. |
| `ASH_HISTORY` | on | Set to `off` to disable persistent storage. |
| `ASH_HISTORY_DEDUP` | off | Set to `1` to skip adjacent duplicates in the current session. |
| `ASH_HISTORY_IGNORE_SPACE` | off | Set to `1` to skip commands that begin with a space. |
| `ASH_HISTORY_EXCLUDE` | unset | Skip commands that begin with this literal prefix. |

Aliases and variables use ordinary Ash syntax in the startup file. History
is stored in `~/.local/state/ash-shell/history`, or under an absolute
`XDG_STATE_HOME`. New history files use mode 0600. `history -c` clears the
current in-memory list and shared file. Other open shells can still recall
entries they loaded before the clear.

## Development

~~~sh
make debug
make release
make test
make sanitize
make lint
make fuzz FUZZ_RUNS=50000
make bench
~~~

Tests and benchmark scripts use Python 3. Formatting requires clang-format.
`make analyze` runs clang-tidy. `make fuzz-libfuzzer` needs a Clang toolchain
with libFuzzer. Use `CC=clang` or `CC=gcc` to select a compiler and `BUILD`
and `BIN` to select output locations. Installation supports `DESTDIR`.

The [benchmark report](docs/benchmarks.md) records the host, workloads, and
measured timings. The [CI matrix](.github/workflows/ci.yml) covers macOS and
Linux on arm64 and x86-64. The [verification record](docs/verification.md)
lists the environments tested for this version.

MIT license. Copyright (c) 2026 Mikael Kalesaran. [License](LICENSE)
