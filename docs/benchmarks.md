# Local benchmark

- Host: Darwin 27.2.0, arm64
- Hardware: Apple M5, Mac17,3, 16 GiB RAM
- macOS: 27.2.1
- Compiler: Apple clang version 21.0.0 (clang-2100.4.1.1)
- Ash flags: C17, -O2 -DNDEBUG
- Ash: ash-shell 1.0.0
- Bash: GNU bash, version 3.2.57(1)-release (arm64-apple-darwin26)
- Zsh: zsh 5.9 (arm64-apple-darwin26.0)

Wall time in milliseconds. One first observed trial per workload, three warmups, then 35 timed trials. User startup files disabled. Standard streams use the null device except for captured diagnostics. First observations use the host's existing filesystem caches.

| Workload | Shell | First | Warm median | Warm p95 |
| --- | --- | ---: | ---: | ---: |
| Startup and exit | Ash | 3.838 | 2.429 | 2.658 |
| Startup and exit | Bash | 3.256 | 2.751 | 5.618 |
| Startup and exit | Zsh | 4.850 | 2.793 | 3.048 |
| One builtin | Ash | 2.530 | 2.381 | 2.714 |
| One builtin | Bash | 3.121 | 2.658 | 2.940 |
| One builtin | Zsh | 2.836 | 2.832 | 3.130 |
| One native process | Ash | 3.968 | 3.924 | 4.332 |
| One native process | Bash | 4.205 | 3.422 | 3.943 |
| One native process | Zsh | 3.620 | 3.543 | 3.875 |
| 10,000 builtins | Ash | 55.281 | 40.632 | 43.115 |
| 10,000 builtins | Bash | 42.166 | 40.628 | 44.706 |
| 10,000 builtins | Zsh | 39.150 | 41.643 | 44.467 |
| 30 native processes | Ash | 44.448 | 44.422 | 48.357 |
| 30 native processes | Bash | 46.822 | 45.012 | 46.507 |
| 30 native processes | Zsh | 42.971 | 45.222 | 49.596 |
| 16 MiB, three pipeline stages | Ash | 8.886 | 9.089 | 10.133 |
| 16 MiB, three pipeline stages | Bash | 9.387 | 9.485 | 10.458 |
| 16 MiB, three pipeline stages | Zsh | 9.529 | 9.652 | 10.382 |

- Lexer plus parser, including AST allocation and cleanup: 128.8 MiB/s median across 9 trials, each parsing 7424 bytes 512 times.
- Interactive PTY startup: 7.035 ms median across 5 launches. Elapsed time measured from before PTY fork to the first prompt.
- Interactive RSS after two seconds idle: 1872 KiB median across 5 launches, reported by ps.
- Interactive process CPU time did not change at ps display precision in 5/5 two-second idle windows. Median wait4 CPU time for the entire PTY process lifetime was 5.066 ms.

## Allocation change

An interleaved development comparison of 10,000 unquoted builtin commands
used 13 timed trials per build after three warmups. Median wall time went
from 51.072 ms to 48.011 ms after avoiding unused alias copies and expansion
buffers for literal words. That trial used a trailing space after each command
separator and ran before the final terminal hardening. The table above shows
the release build.
