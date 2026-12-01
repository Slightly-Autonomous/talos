import contextlib
import hashlib
import io
import os
import pathlib
import stat
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import hubctl  # noqa: E402

COMMIT = "a" * 40

# Records its arguments and input, then does what $FAKE_* says.
FAKE_SSH = """#!/bin/sh
for last; do :; done
echo "$last" >> "$FAKE_DIR/commands"
printf '%s\\n' "$@" > "$FAKE_DIR/options"
case "$last" in
  *" stage "*) cat > "$FAKE_DIR/uploaded"; exit "${FAKE_STAGE:-0}";;
  *systemctl*) exit "${FAKE_START:-0}";;
  *) printf 'log \\033[2J line\\n';;
esac
"""


class HubctlTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = pathlib.Path(tmp.name)
        ssh = self.dir / "bin" / "ssh"
        ssh.parent.mkdir()
        ssh.write_text(FAKE_SSH)
        ssh.chmod(ssh.stat().st_mode | stat.S_IXUSR)
        env = mock.patch.dict(os.environ, {"PATH": f"{ssh.parent}:{os.environ['PATH']}",
                                           "FAKE_DIR": str(self.dir)})
        env.start()
        self.addCleanup(env.stop)
        self.build = self.dir / "out" / COMMIT
        (self.build / "release").mkdir(parents=True)
        self.write_binary(b"binary built from " + COMMIT.encode())

    def write_binary(self, data):
        (self.build / "release" / "talos_hub").write_bytes(data)
        digest = hashlib.sha256(data).hexdigest()
        (self.build / "release" / "SHA256SUMS").write_text(f"{digest}  talos_hub\n")
        return digest

    def run_ctl(self, *args, host="pi", **env):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, env), contextlib.redirect_stdout(out), \
                contextlib.redirect_stderr(err):
            code = hubctl.main(["--host", host, *args])
        return code, out.getvalue(), err.getvalue()

    def commands(self):
        path = self.dir / "commands"
        return path.read_text().splitlines() if path.exists() else []

    def test_deploy_uploads_the_exact_file_then_switches(self):
        digest = self.write_binary(b"exact bytes \x00\xff " + COMMIT.encode())
        code, out, _ = self.run_ctl("deploy", str(self.build))
        self.assertEqual(code, 0)
        self.assertEqual((self.dir / "uploaded").read_bytes(),
                         (self.build / "release" / "talos_hub").read_bytes())
        stage, start, log = self.commands()
        self.assertTrue(stage.endswith(f"talos_update.py stage {COMMIT} {digest}"))
        self.assertEqual(start, f"sudo -n systemctl start talos-update@{COMMIT}.service")
        self.assertIn("journalctl", log)
        self.assertNotIn("\x1b", out)

    def test_a_refused_upload_never_switches(self):
        code, out, _ = self.run_ctl("deploy", str(self.build), FAKE_STAGE="1")
        self.assertEqual((code, len(self.commands())), (1, 1))
        self.assertIn("NOT uploaded", out)

    def test_a_failed_switch_is_reported_as_failed(self):
        code, out, _ = self.run_ctl("rollback", COMMIT, FAKE_START="1")
        self.assertEqual(code, 1)
        self.assertIn("NOT updated", out)

    def test_a_lost_connection_says_to_check_the_status(self):
        code, _, err = self.run_ctl("rollback", COMMIT, FAKE_START="255")
        self.assertEqual(code, 2)
        self.assertIn("run status", err)

    def test_bad_builds_never_reach_the_pi(self):
        release = self.build / "release"
        (release / "UNTESTED").touch()
        self.assertIn("skipped its tests", self.run_ctl("deploy", str(self.build))[2])
        (release / "UNTESTED").unlink()
        (release / "talos_hub").write_bytes(b"changed " + COMMIT.encode())
        self.assertIn("does not match", self.run_ctl("deploy", str(self.build))[2])
        self.write_binary(b"built from another commit")
        self.assertIn("not built from this commit", self.run_ctl("deploy", str(self.build))[2])
        (release / "talos_hub").unlink()
        self.assertIn("not a finished build", self.run_ctl("deploy", str(self.build))[2])
        self.assertIn("full commit", self.run_ctl("deploy", str(self.dir))[2])
        self.assertIn("full commit", self.run_ctl("rollback", "main; reboot")[2])
        self.assertEqual(self.commands(), [])

    def test_the_host_cannot_be_an_ssh_option_and_its_key_is_always_checked(self):
        for host in ("-oProxyCommand=touch x", "pi;id", "a b", "x@-oy", ""):
            self.assertEqual(self.run_ctl("status", host=host)[0], 2)
        self.assertEqual(self.commands(), [])
        self.assertEqual(self.run_ctl("status", host="talos@hub.local")[0], 0)
        options = (self.dir / "options").read_text()
        self.assertIn("StrictHostKeyChecking=yes", options)
        self.assertIn("BatchMode=yes", options)

    def test_logs_cannot_control_the_terminal(self):
        code, out, _ = self.run_ctl("logs", "--lines", "999999")
        self.assertEqual((code, out), (0, "log ?[2J line\n"))
        self.assertIn("-n 5000", self.commands()[0])


if __name__ == "__main__":
    unittest.main()
