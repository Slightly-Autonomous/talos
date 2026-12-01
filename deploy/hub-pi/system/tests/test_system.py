import getpass
import io
import os
import pathlib
import stat
import sys
import tarfile
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import talos_backup as tb  # noqa: E402
import talos_reserve as tr  # noqa: E402

KEY = "age1" + "q" * 58


class Base(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = pathlib.Path(tmp.name)


class ReserveTest(Base):
    def setUp(self):
        super().setUp()
        self.path, self.sizes = self.dir / "reserve", []

    def keep(self, free):
        return tr.keep_reserve(self.path, free, lambda fd, start, n: self.sizes.append(n))

    def test_it_is_made_with_room_to_spare_and_released_once_when_space_runs_out(self):
        self.assertEqual(self.keep(tr.CREATE_ABOVE - 1), "")
        self.assertEqual(self.keep(tr.CREATE_ABOVE), "created")
        self.assertEqual(self.sizes, [tr.RESERVE_BYTES])
        self.assertEqual(self.keep(tr.RELEASE_BELOW), "")
        self.assertEqual(self.keep(tr.RELEASE_BELOW - 1), "released")
        self.assertFalse(self.path.exists())
        # The space it gave back must not be taken away again.
        self.assertEqual(self.keep(tr.RELEASE_BELOW - 1 + tr.RESERVE_BYTES), "")
        # Making it can't cause disk_low (512 MiB).
        self.assertGreater(tr.CREATE_ABOVE - tr.RESERVE_BYTES, 512 * tr.MIB)

    def test_a_failed_or_interrupted_attempt_leaves_nothing(self):
        def full(fd, start, n):
            raise OSError(28, "disk full")
        with self.assertRaises(OSError):
            tr.keep_reserve(self.path, tr.CREATE_ABOVE, full)
        self.assertEqual(list(self.dir.iterdir()), [])
        (self.dir / "reserve.partial").write_bytes(b"x")  # a power cut
        self.assertEqual(self.keep(0), "")
        self.assertEqual(list(self.dir.iterdir()), [])


class BackupTest(Base):
    def setUp(self):
        super().setUp()
        self.etc, self.state = self.dir / "etc", self.dir / "state"
        (self.etc / "secrets").mkdir(parents=True)
        self.state.mkdir()
        (self.etc / "hub.yaml").write_text("config")
        (self.etc / "secrets" / "device-keys.yaml").write_text("DEVICE KEY")
        (self.etc / "backup-recipient").write_text(KEY + "\n")
        # Run as: as_user <user> -- <hub> snapshot <config> <copy>
        self.hub = self.script("hub", 'printf "database of $2" > "$3"')
        self.as_user = self.script("as_user", 'shift 2; exec "$@"')
        # "Encrypts" by adding its arguments in front.
        self.age = self.script("age", 'echo "$@"; cat')

    def script(self, name, body):
        path = self.dir / name
        path.write_text(f"#!/bin/sh\n{body}\n")
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def run_backup(self):
        out = self.dir / "out"
        with open(out, "wb") as f:
            tb.backup(self.etc, self.state, self.hub, getpass.getuser(), f,
                      age=str(self.age), as_user=(str(self.as_user),))
        return out.read_bytes()

    def test_it_holds_the_database_and_configuration_and_leaves_nothing_behind(self):
        head, body = self.run_backup().split(b"\n", 1)
        self.assertEqual(head.decode(), f"--encrypt --recipient {KEY}")
        with tarfile.open(fileobj=io.BytesIO(body)) as tar:
            names = tar.getnames()
            self.assertEqual(tar.extractfile("journal.db").read().decode(),
                             f"database of {self.etc / 'hub.yaml'}")
        self.assertIn("etc-talos/secrets/device-keys.yaml", names)
        self.assertEqual(list(self.state.iterdir()), [])

    def test_failures_are_errors_and_leave_nothing_behind(self):
        cases = [("hub", "exit 1", "could not be copied"),
                 ("age", "cat >/dev/null; exit 1", "age failed"),
                 ("age", "exec <&-; exit 1", "age failed|could not be written")]
        for name, body, why in cases:
            with self.subTest(name=name, body=body):
                self.setUp()
                self.script(name, body)
                (self.etc / "large").write_bytes(os.urandom(1 << 20))  # more than a pipe holds
                with self.assertRaisesRegex(tb.Error, why):
                    self.run_backup()
                self.assertEqual(list(self.state.iterdir()), [])

    def test_only_one_public_key_is_accepted(self):
        path = self.etc / "backup-recipient"
        for text, why in (("", "one age public key"), (KEY + "\n" + KEY, "one age public key"),
                          ("ssh-ed25519 AAAA", "one age public key"),
                          ("--help", "one age public key"),
                          ("AGE-SECRET-KEY-1ABC", "PRIVATE key")):
            with self.subTest(text=text):
                path.write_text(text)
                with self.assertRaisesRegex(tb.Error, why) as caught:
                    self.run_backup()
                self.assertNotIn("1ABC", str(caught.exception))
        path.unlink()
        with self.assertRaisesRegex(tb.Error, "can't be read"):
            self.run_backup()


if __name__ == "__main__":
    unittest.main()
