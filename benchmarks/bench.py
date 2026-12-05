import argparse
import math
import os
from pathlib import Path
import platform
import pty
import select
import shutil
import signal
import statistics
import subprocess
import tempfile
import time


def capture(argv, **kwargs):
    return subprocess.check_output(argv, text=True, stderr=subprocess.DEVNULL,
                                   timeout=15, **kwargs).strip()


def hardware():
    if platform.system() == "Darwin":
        cpu, model, memory = capture(
            ["sysctl", "-n", "machdep.cpu.brand_string", "hw.model", "hw.memsize"]
        ).splitlines()
        return f"{cpu}, {model}, {int(memory) / (1024 ** 3):g} GiB RAM"
    try:
        lines = Path("/proc/cpuinfo").read_text().splitlines()
        return next(line.split(":", 1)[1].strip() for line in lines
                    if line.startswith(("model name", "Hardware")) and ":" in line)
    except (StopIteration, OSError):
        return platform.processor() or platform.machine()


def elapsed(command, directory, env):
    start = time.perf_counter_ns()
    subprocess.run(command, cwd=directory, env=env, stdin=subprocess.DEVNULL,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True, timeout=20)
    return (time.perf_counter_ns() - start) / 1e6


def p95(samples):
    return sorted(samples)[math.ceil(len(samples) * 0.95) - 1]


def idle(executable, directory, env, seconds):
    started = time.perf_counter_ns()
    pid, fd = pty.fork()
    if not pid:
        os.chdir(directory)
        os.execve(executable, [executable, "--no-rc"], env)
    reaped = False
    try:
        seen = b""
        deadline = time.monotonic() + 5
        while b"~ > " not in seen:
            remaining = max(0, deadline - time.monotonic())
            if not select.select([fd], [], [], remaining)[0]:
                raise RuntimeError("interactive prompt timed out")
            data = os.read(fd, 65536)
            if not data:
                raise RuntimeError("interactive shell closed before its prompt")
            seen += data
        startup = (time.perf_counter_ns() - started) / 1e6
        before = capture(["ps", "-p", str(pid), "-o", "time=", "-o", "rss="]).split()
        time.sleep(seconds)
        after = capture(["ps", "-p", str(pid), "-o", "time=", "-o", "rss="]).split()
        os.write(fd, b"\x04")
        while time.monotonic() < deadline + seconds:
            if select.select([fd], [], [], 0.02)[0]:
                try:
                    os.read(fd, 65536)
                except OSError:
                    pass
            done, status, usage = os.wait4(pid, os.WNOHANG)
            if done:
                reaped = True
                if status:
                    raise RuntimeError(f"interactive benchmark exit status {status}")
                return startup, before, after, usage.ru_utime + usage.ru_stime
        raise RuntimeError("interactive shell did not exit")
    finally:
        if not reaped:
            os.kill(pid, signal.SIGKILL)
        os.close(fd)
        if not reaped:
            os.waitpid(pid, 0)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("ash", type=lambda value: str(Path(value).resolve()))
    parser.add_argument("parse_benchmark", type=lambda value: str(Path(value).resolve()))
    parser.add_argument("--samples", type=int, default=35)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--flags", default="-O2 -DNDEBUG")
    args = parser.parse_args()
    if args.samples < 5:
        parser.error("--samples must be at least 5")
    shells = [("Ash", [args.ash, "--no-rc"])]
    if bash := shutil.which("bash"):
        shells.append(("Bash", [bash, "--noprofile", "--norc"]))
    if zsh := shutil.which("zsh"):
        shells.append(("Zsh", [zsh, "-f"]))
    env = {"PATH": "/usr/bin:/bin", "LC_ALL": "C", "TERM": "xterm-256color",
           "NO_COLOR": "1", "ASH_HISTORY": "off"}
    print("# Local benchmark")
    print()
    print(f"- Host: {platform.system()} {platform.release()}, {platform.machine()}")
    print(f"- Hardware: {hardware()}")
    if platform.system() == "Darwin":
        print(f"- macOS: {capture(['sw_vers', '-productVersion'])}")
    print(f"- Compiler: {capture([args.cc, '--version']).splitlines()[0]}")
    print(f"- Ash flags: C17, {args.flags}")
    for name, prefix in shells:
        version = capture([prefix[0], "--version"]).splitlines()[0]
        print(f"- {name}: {version}")
    print()
    print(f"Wall time in milliseconds. One first observed trial per workload, three warmups, "
          f"then {args.samples} timed trials. User startup files disabled. Standard streams use "
          "the null device except for captured diagnostics. First observations use "
          "the host's existing filesystem caches.")
    print()
    print("| Workload | Shell | First | Warm median | Warm p95 |")
    print("| --- | --- | ---: | ---: | ---: |")
    with tempfile.TemporaryDirectory() as directory:
        env.update(HOME=os.path.realpath(directory), XDG_STATE_HOME=directory)
        (Path(directory) / "data").write_bytes(b"ash\n" * (16 * 1024 * 1024 // 4))
        workloads = [
            ("Startup and exit", ""),
            ("One builtin", "true"),
            ("One native process", "/usr/bin/true"),
            ("10,000 builtins", "true;" * 10000),
            ("30 native processes", "/usr/bin/true;" * 30),
            ("16 MiB, three pipeline stages", "cat data | cat | wc -c"),
        ]
        for title, shell_input in workloads:
            for name, prefix in shells:
                command = [*prefix, "-c", shell_input]
                first = elapsed(command, directory, env)
                for _ in range(3):
                    elapsed(command, directory, env)
                samples = [elapsed(command, directory, env) for _ in range(args.samples)]
                print(f"| {title} | {name} | {first:.3f} | "
                      f"{statistics.median(samples):.3f} | {p95(samples):.3f} |")
        idle_trials = [idle(args.ash, directory, env, 2) for _ in range(5)]
    rates = []
    for _ in range(9):
        size, repeat, seconds = capture([args.parse_benchmark]).split()
        rates.append(int(size) * int(repeat) / (1024 ** 2 * float(seconds)))
    startup = [trial[0] for trial in idle_trials]
    resident = [int(trial[2][1]) for trial in idle_trials]
    cpu_total = [trial[3] * 1000 for trial in idle_trials]
    unchanged = sum(trial[1][0] == trial[2][0] for trial in idle_trials)
    print()
    print(f"- Lexer plus parser, including AST allocation and cleanup: "
          f"{statistics.median(rates):.1f} MiB/s median across 9 trials, "
          f"each parsing {size} bytes {repeat} times.")
    print(f"- Interactive PTY startup: {statistics.median(startup):.3f} ms median "
          "across 5 launches. Elapsed time measured from before PTY fork to the first prompt.")
    print(f"- Interactive RSS after two seconds idle: {statistics.median(resident):.0f} KiB "
          "median across 5 launches, reported by ps.")
    print(f"- Interactive process CPU time did not change at ps display precision in "
          f"{unchanged}/5 two-second idle windows. Median wait4 CPU time for the entire "
          f"PTY process lifetime was {statistics.median(cpu_total):.3f} ms.")


if __name__ == "__main__":
    main()
