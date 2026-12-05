# Ash 1.0.0 verification

The lexer produces tokens with source offsets. The parser builds chains of
pipelines that borrow token words. Expansion resolves arguments and
redirections immediately before execution. Foreground builtins can change
shell state. External commands and pipeline stages run as native processes.
A launch gate holds children until process grouping and terminal handoff
are complete. Signal handlers wake the main loop through a nonblocking
pipe, and the main loop records child state with waitpid.

## Tested platforms

| Environment | Compiler | Result |
| --- | --- | --- |
| macOS 27.2.1 arm64, Apple M5 | Apple Clang 21.0.0 | Strict release build and full suite passed |
| macOS 27.2.1, x86-64 Mach-O under Rosetta | Apple Clang 21.0.0 | Strict release build and full suite passed |
| Alpine Linux 3.25 arm64, kernel 7.3.7 in an isolated QEMU guest | GCC 15.2.0 | Strict release build and full suite passed as an unprivileged user |

The suite contains 4 C unit groups, 20 command and script integration
tests, and 8 PTY tests. It exercises terminal handoff, stop and resume,
Ctrl+C, Ctrl+D, history, completion, resizing, bracketed paste, terminal
mode restoration, 66 pipeline stages, descriptor exhaustion during launch,
signal interruption, and reaping while waiting for input. The Linux job
control test also passed 10 consecutive reruns. Installation and removal
were tested against disposable destinations on macOS and Linux.

## Memory and static checks

- AddressSanitizer and UndefinedBehaviorSanitizer ran the full suite on
  macOS arm64 with halt-on-error enabled.
- The deterministic syntax fuzzer ran 100,000 inputs under both sanitizers
  with seed 761cfd27.
- A macOS leaks run against a temporary debuggable copy reported zero leaked
  blocks for a smoke workload with assignments, an alias, a pipeline,
  redirection, and an asynchronous job.
- The Apple Clang static analyzer and clang-format checks passed. The CI
  workflow configures clang-tidy, coverage-guided libFuzzer, and Linux leak
  detection for hosted verification.

## Fixed during verification

- Darwin rejected polling the controlling-terminal proxy. Ash now opens the
  underlying terminal device for its editor on Darwin.
- A closed builtin stdout could retain buffered bytes on Darwin. Builtins
  now write directly to the active descriptor.
- A Linux job continuation exposed interrupted output. Shell-owned writes now
  retry unrelated interruptions and allow termination to interrupt a blocked
  builtin.
- Physical line joins now occur before token recognition, and empty quoted
  segments no longer create extra fields alongside split expansion results.
- Oversized interactive input is rejected before execution. Bracketed paste
  buffers its input before inserting it, so a truncated prefix cannot run.
- Non-interactive stdin waits handle child-exit notifications even when
  the input producer is idle.

## Remaining verification

The workflow is configured for Linux x86-64, hosted macOS Intel, and the
Linux Clang jobs. Those hosted runs remain pending. The benchmark report
contains first-observed and warm timings. Cold-cache timings remain unmeasured.

Ash's supported grammar and its limits are listed in the
[manual](ash-shell.1). The interactive editor uses terminal character widths
from the locale. Complex grapheme and emoji rendering depends on the
terminal. [Benchmarks](benchmarks.md)
