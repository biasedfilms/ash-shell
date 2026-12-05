import os
import resource
import select
import signal
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

ASH = str(Path(sys.argv.pop(1)).resolve())


class ShellTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.env = dict(os.environ, HOME=str(self.root), LC_ALL="C")

    def run_ash(self, program, *args, timeout=8, **kwargs):
        return subprocess.run([ASH, "--no-rc", "-c", program, *args],
                              cwd=self.root, env=self.env, capture_output=True,
                              text=True, timeout=timeout, **kwargs)

    def check(self, program, output, status=0, *, timeout=8):
        result = self.run_ash(program, timeout=timeout)
        self.assertEqual(result.returncode, status, result.stderr)
        self.assertEqual(result.stdout, output)
        return result

    def test_native(self):
        self.check("/usr/bin/printf '%s\\n' native", "native\n")
        self.check("printf '%s\\n' PATH", "PATH\n")

    def test_long_formatted_output(self):
        name = "x" * 300
        result = self.check(f"help {name}", "", 1)
        self.assertEqual(result.stderr, f"ash: help: unknown builtin: {name}\n")
        self.check(f"alias long='echo {name}'; type long",
                   f"long is aliased to 'echo {name}'\n")

    def test_quotes(self):
        self.check(r"""X='a b'; printf '<%s>\n' "$X" $X "" '\n' a\ b "\q" """,
                   "<a b>\n<a>\n<b>\n<>\n<\\n>\n<a b>\n<\\q>\n")
        self.check("printf '<%s>\\n' ${UNKNOWN-word}", "", 2)
        self.check("printf '<%s>\\n' ~", f"<{self.root}>\n")

    def test_continuations_and_quoted_null_fields(self):
        self.check("NAME\\\n=Ash; LONGNAME=Joined; echo \"$LONG\\\nNAME\"; "
                   "true &\\\n& echo \"$NAME\"; echo tail\\\n", "Joined\nAsh\ntail\n")
        self.check("echo hi 2\\\n>file; cat file", "hi\n")
        self.check("echo first # comment\\\necho second", "first\nsecond\n")
        self.check("""X='  a '; printf '<%s>\\n' ""$X $X"" "$MISSING" """,
                   "<a>\n<a>\n<>\n")

    def test_comments_and_globs(self):
        (self.root / "a x.c").touch()
        (self.root / "b.c").touch()
        self.check("""printf '<%s>\n' *.c '*.c' no* hi#there # | false
printf '%s\n' continued""", "<a x.c>\n<b.c>\n<*.c>\n<no*>\n<hi#there>\ncontinued\n")

    def test_operators(self):
        self.check("false && echo no || echo recovered; true || false && echo yes",
                   "recovered\nyes\n")
        self.check("printf 'b\\na\\n' |\n sort | head -n 1", "a\n")
        self.check("true | false; echo $?; false | true; echo $?", "1\n0\n")

    def test_redirection_order(self):
        self.check("""sh -c 'echo out; echo err >&2' 2>&1 > file
sh -c 'echo out; echo err >&2' > both 2>&1
echo more >> both; cat < file; cat both
echo hidden 1>&-; echo ok""", "err\nout\nout\nerr\nmore\nok\n")

    def test_redirection_failure_restores_parent(self):
        result = self.check("echo lost > file 2> absent/f; echo kept; cat file", "kept\n")
        self.assertIn("absent/f", result.stderr)

    def test_variables(self):
        self.check("""A=one; sh -c 'echo "${A-unset}"'; export A
A=two sh -c 'echo "$A"'; echo "$A"
unset A; echo "<$A>"; A=x B=$A; echo "$B" """,
                   "unset\ntwo\none\n<>\nx\n")

    def test_builtins(self):
        self.check("""mkdir sub; (""", "", 2)
        self.check("""mkdir sub; cd sub; pwd; cd -; pwd
alias say='echo hello'; say world; unalias say
type echo; command -v printf; command echo ok""",
                   f"{self.root}/sub\n{self.root}\n{self.root}\nhello world\n"
                   f"echo is a shell builtin\n{self.which('printf')}\nok\n")

    def which(self, command):
        return shutil.which(command, path=self.env.get("PATH"))

    def test_scripts_and_source(self):
        (self.root / "script.ash").write_text(
            'echo "$0|$1|$2|$#"; source ./child.ash; echo "$A"\n')
        (self.root / "child.ash").write_text('A=kept\n')
        result = subprocess.run([ASH, "script.ash", "a b", "c"], cwd=self.root,
                                env=self.env, capture_output=True, text=True, timeout=8)
        self.assertEqual((result.returncode, result.stdout), (0, "script.ash|a b|c|2\nkept\n"))

    def test_status_and_recovery(self):
        for program, status in [("absent-program-ash", 127), ("./", 126),
                                ("echo '", 2), ("echo | | cat", 2),
                                ("echo > ", 2), ("exit 23", 23)]:
            with self.subTest(program=program):
                self.check(program, "", status)

    def test_background(self):
        self.check("false & p=$!; wait $p; echo $?:$p | cut -d: -f1", "1\n")
        self.check("false || echo async > out & wait; cat out", "async\n")
        self.check("sleep 0.05 & cat </dev/null; wait; echo done", "done\n")


    def test_reference_shell(self):
        reference = shutil.which("sh")
        for program in [
            "A='a b'; printf '<%s>\\n' \"$A\" $A $" "{A}",
            "printf '%s\\n' 'one' \"two three\" four\\ five",
            "false && echo no || true && echo yes",
            "printf 'b\\na\\n' | sort; false | true; echo $?",
            "export V=before; V=after env | grep '^V='; echo \"$V\"",
            "echo first > one; echo last >> one; cat < one",
        ]:
            with self.subTest(program=program):
                expected = subprocess.run([reference, "-c", program], cwd=self.root,
                                          env=self.env, capture_output=True, text=True, timeout=8)
                self.check(program, expected.stdout, expected.returncode)

    def test_pipeline_scale_and_unwinding(self):
        self.check("printf 'payload\\n'" + " | cat" * 65, "payload\n", timeout=30)
        self.check("true" + "; true" * 5000, "")

        def lower_descriptors():
            _, maximum = resource.getrlimit(resource.RLIMIT_NOFILE)
            resource.setrlimit(resource.RLIMIT_NOFILE, (16, maximum))

        result = self.run_ash("echo side-effect > marker | cat | cat; echo $?",
                              preexec_fn=lower_descriptors)
        self.assertEqual((result.returncode, result.stdout), (0, "125\n"), result.stderr)
        self.assertFalse((self.root / "marker").exists())

    def test_long_and_binary_input(self):
        program = b"X='" + b"x" * 200000 + b"'; true\n"
        for data, status in [(program, 0), (b"echo \xff\n", 0), (b"echo x\0y\n", 2),
                             (b"x" * (1024 * 1024 + 1) + b"\n", 2)]:
            with self.subTest(length=len(data)):
                result = subprocess.run([ASH, "--no-rc"], input=data, cwd=self.root,
                                        env=self.env, capture_output=True, timeout=8)
                self.assertEqual(result.returncode, status, result.stderr)
                if data == b"echo \xff\n":
                    self.assertEqual(result.stdout, b"\xff\n")

    def test_stdin_belongs_to_native_command(self):
        result = subprocess.run([ASH], input=b"head -n 1\nnative input\n",
                                capture_output=True, cwd=self.root, env=self.env, timeout=8)
        self.assertEqual((result.returncode, result.stdout), (0, b"native input\n"))

    def test_native_failure_and_environment(self):
        native = self.root / "native"
        native.write_text("#!/bin/sh\nprintf '%s\\n' os-executed\n")
        self.check("./native", "", 126)
        native.chmod(0o700)
        self.check("PATH=.:$PATH native; ./native", "os-executed\nos-executed\n")
        native.write_text("echo must-not-run\n")
        self.check("./native", "", 126)
        self.check("A=old; A=new echo \"$A\"; echo \"$A\"; env A=only env | grep '^A='",
                   "old\nold\nA=only\n")
        self.check("printf data 3>file 1>&3; cat file", "data")


    def test_shell_signal_interrupts_native_job(self):
        process = subprocess.Popen([ASH, "-c",
                                    "sh -c 'echo ready; exec sleep 15'; echo unexpected"],
                                   cwd=self.root, env=self.env, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE)
        try:
            self.assertTrue(select.select([process.stdout], [], [], 3)[0])
            self.assertEqual(process.stdout.readline(), b"ready\n")
            process.send_signal(signal.SIGTERM)
            output, error = process.communicate(timeout=3)
            self.assertEqual((process.returncode, output), (128 + signal.SIGTERM, b""), error)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()

    def test_interrupt_builtin_blocked_on_stdout(self):
        script = self.root / "blocked.ash"
        script.write_text("echo ready >&2\necho '" + "x" * 200000 + "'\n")
        process = subprocess.Popen([ASH, str(script)], cwd=self.root, env=self.env,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            self.assertTrue(select.select([process.stderr], [], [], 3)[0])
            self.assertEqual(process.stderr.readline(), b"ready\n")
            self.assertTrue(select.select([process.stdout], [], [], 3)[0])
            process.send_signal(signal.SIGTERM)
            self.assertEqual(process.wait(timeout=3), 128 + signal.SIGTERM)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdout.close()
            process.stderr.close()

    def test_background_reaped_while_reading_stdin(self):
        process = subprocess.Popen([ASH], cwd=self.root, env=self.env,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE)
        try:
            process.stdin.write(b"false & p=$!; echo $p\n")
            process.stdin.flush()
            self.assertTrue(select.select([process.stdout], [], [], 3)[0])
            child = int(process.stdout.readline())
            for _ in range(30):
                if sys.platform.startswith("linux"):
                    try:
                        state = Path(f"/proc/{child}/stat").read_text().rsplit(") ", 1)[1][0]
                    except (FileNotFoundError, ProcessLookupError):
                        state = ""
                else:
                    result = subprocess.run(["ps", "-p", str(child), "-o", "stat="],
                                            capture_output=True, text=True, timeout=2)
                    self.assertIn(result.returncode, (0, 1), result.stderr)
                    state = result.stdout.strip()
                if not state:
                    break
                time.sleep(0.025)
            self.assertFalse(state, f"child {child} still exists in state {state}")
            out, err = process.communicate(b'wait "$p"; echo $?\n', timeout=3)
            self.assertEqual((process.returncode, out), (0, b"1\n"), err)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


if __name__ == "__main__":
    unittest.main()
