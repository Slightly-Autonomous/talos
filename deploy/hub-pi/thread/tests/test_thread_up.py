import io
import ipaddress
import pathlib
import socket
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import talos_thread_up as up  # noqa: E402

KEY = bytes(range(0x40, 0x50))
PREFIX = bytes.fromhex("fd112233445566aa")


def dataset(key=KEY, prefix=PREFIX, name=b"talos-test", order=1):
    fields = [bytes([0, 3, 0, 0, 15]), bytes([1, 2, 0x12, 0x34]), bytes([3, len(name)]) + name,
              bytes([up.TLV_NETWORK_KEY, len(key)]) + key,
              bytes([up.TLV_MESH_LOCAL, len(prefix)]) + prefix]
    return b"".join(fields[::order])


ADDRESS = "fd11:2233:4455:66aa:7461:6c6f:7300:1"


class FakeDaemon:
    """ot-daemon and Linux as the real ones behave together (measured 2026-11-30).

    Linux's addresses are copied to OpenThread. An address added to OpenThread stays there only.
    """

    def __init__(self, stored=None, silent=0, attach_after=2, copies=True):
        self.stored, self.silent, self.attach_after = stored, silent, attach_after
        self.linux, self.up, self.role, self.polls = [], False, "disabled", 0
        self.writes, self.dataset_error, self.copies = [], None, copies

    def restart(self):  # settings survive; the interface and its addresses are gone
        self.linux, self.up, self.role, self.polls = [], False, "disabled", 0

    def has(self, address):
        return address in self.linux

    def add(self, address):
        if not self.up:
            raise up.NotReady("'ip addr add' failed")
        self.writes.append("linux address")
        self.linux.append(address)

    def __call__(self, command):
        if self.silent > 0:
            self.silent -= 1
            raise up.NotReady("ot-daemon does not answer")
        if command == "state":
            if self.role == "detached":
                self.polls += 1
                if self.polls >= self.attach_after:
                    self.role = "leader"
            return [self.role]
        if command == "dataset active -x":
            if self.dataset_error:
                raise up.NotReady(self.dataset_error)
            if self.stored is None:
                raise up.NotReady("ot-daemon refused 'dataset' (error 23)")
            return [self.stored.hex()]
        if command == "ipaddr":
            # OpenThread prints addresses its own way, not compressed.
            mine = [":".join(f"{int(g, 16):x}" for g in
                             ipaddress.ip_address(a).exploded.split(":")) for a in self.linux]
            return ["fe80:0:0:0:1:2:3:4"] + (mine if self.copies else [])
        if command == "ifconfig":
            return ["up" if self.up else "down"]
        self.writes.append(command.split()[0] + " " + command.split()[1])
        if command.startswith("dataset set active "):
            self.stored = bytes.fromhex(command.split()[-1])
        elif command == "ifconfig up":
            self.up = True
        elif command == "thread start":
            self.role = "detached"
        else:
            raise AssertionError(command)
        return []


class Clock:
    def __init__(self):
        self.t = 0.0

    def now(self):
        return self.t

    def sleep(self, s):
        self.t += s


def run(daemon, wanted=None, **kw):
    c = Clock()
    return up.bring_up(daemon, daemon, wanted or dataset(), sleep=c.sleep, now=c.now, **kw)


class BringUp(unittest.TestCase):
    def test_first_start_sets_everything_and_a_second_run_changes_nothing(self):
        d = FakeDaemon(silent=3)
        self.assertEqual(run(d), ["dataset", "interface", "thread", "address"])
        d.writes.clear()
        self.assertEqual(run(d), [])
        self.assertEqual(run(d, check=True), [])
        self.assertEqual(d.writes, [])

    def test_a_daemon_restart_restores_the_address_and_thread_but_not_the_dataset(self):
        d = FakeDaemon()
        run(d)
        d.restart()
        self.assertEqual(run(d), ["interface", "thread", "address"])

    def test_a_different_network_is_a_fault_and_nothing_is_written(self):
        for other in (dataset(key=bytes(16)), dataset(prefix=bytes.fromhex("fd99000000000001")),
                      dataset(name=b"other")):
            d = FakeDaemon(stored=other)
            with self.assertRaises(up.Fault) as e:
                run(d)
            self.assertEqual(d.writes, [])
            self.assertEqual(d.stored, other)
            self.assertNotIn(KEY.hex(), str(e.exception))

    def test_the_same_fields_in_another_order_are_the_same_network(self):
        d = FakeDaemon(stored=dataset(order=-1))
        self.assertEqual(run(d), ["interface", "thread", "address"])

    def test_an_unreadable_dataset_is_never_taken_for_a_missing_one(self):
        for error in ("ot-daemon does not answer", "ot-daemon refused 'dataset' (error 13)"):
            d = FakeDaemon(stored=dataset(key=bytes(16)))
            d.dataset_error = error
            with self.assertRaises(up.NotReady):
                run(d)
            self.assertEqual(d.writes, [])

    def test_check_never_changes_anything(self):
        for d in (FakeDaemon(), FakeDaemon(stored=dataset()), FakeDaemon(silent=1)):
            with self.assertRaises(up.NotReady):
                run(d, check=True)
            self.assertEqual(d.writes, [])

    def test_an_address_on_one_side_only_is_not_up(self):
        # Linux has it but Thread never copies it: nodes' packets would be dropped.
        d = FakeDaemon(copies=False)
        with self.assertRaisesRegex(up.NotReady, "both"):
            run(d, wait_s=5)
        # Thread attached but Linux lost it: the hub would be deaf. --check sees
        # it, and the next run repairs only that.
        d = FakeDaemon()
        run(d)
        d.linux.clear()
        with self.assertRaisesRegex(up.NotReady, "Linux"):
            run(d, check=True)
        self.assertEqual(run(d), ["address"])

    def test_giving_up_is_bounded(self):
        with self.assertRaises(up.NotReady):
            run(FakeDaemon(silent=10_000), wait_s=5)
        with self.assertRaises(up.NotReady):
            run(FakeDaemon(attach_after=10_000), wait_s=5)


class Dataset(unittest.TestCase):
    def test_the_address_depends_only_on_the_mesh_local_prefix(self):
        self.assertEqual(up.hub_address(dataset()), ADDRESS)
        self.assertEqual(up.hub_address(dataset(key=bytes(16), name=b"x")), ADDRESS)
        self.assertNotEqual(up.HUB_IID[:6], bytes.fromhex("000000fffe00"))

    def test_bad_datasets_are_faults_that_never_show_the_value(self):
        good = dataset().hex()
        bad = ["", "zz", good[:-1], good[:-2], good + good, "00" * 300,
               dataset(prefix=bytes(8)).hex(), dataset(key=b"short").hex()]
        for text in bad:
            with self.assertRaises(up.Fault) as e:
                up.hub_address(up.parse_dataset(text))
            self.assertNotIn(KEY.hex(), str(e.exception))

    def test_reply_parsing(self):
        p = up.parse_reply
        self.assertEqual(p("> state\nleader\nDone\n> ", "state", "state"), ["leader"])
        self.assertEqual(p("leader\r\nDone\r\n", "state", "state"), ["leader"])
        self.assertEqual(p("Done\n", "ifconfig up", "ifconfig"), [])
        with self.assertRaisesRegex(up.NotReady, r"\(error 23\)"):
            p("Error 23: NotFound\n", "dataset active -x", "dataset")
        for cut in ("", "leader\n"):  # the daemon died while answering
            with self.assertRaises(up.NotReady):
                p(cut, "state", "state")


class CommandLine(unittest.TestCase):
    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp())
        self.file = self.dir / "dataset.hex"
        self.file.write_text(dataset().hex() + "\n")

    def main(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            code = up.main(["--dataset", str(self.file), "--wait", "0", *args])
        return code, out.getvalue() + err.getvalue()

    def test_watch_restores_after_each_restart_and_only_logs_news(self):
        class Stop(Exception):
            pass
        results = [["dataset", "address"], [], [], up.NotReady("no answer"), up.NotReady("no answer"),
                   ["address"], up.Fault("a DIFFERENT network"), up.Fault("a DIFFERENT network"), []]
        said, slept = [], []

        def attempt():
            if not results:
                raise Stop
            result = results.pop(0)
            if isinstance(result, Exception):
                raise result
            return result
        with self.assertRaises(Stop):
            up.watch(attempt, 5, sleep=slept.append, say=said.append)
        self.assertEqual(said, ["restored: dataset, address", "thread up", "thread not up: no answer",
                                "restored: address", "thread up",
                                "THREAD FAULT: a DIFFERENT network", "thread up"])
        self.assertEqual(slept, [5] * 9)

    def test_exit_codes(self):
        self.assertEqual(self.main("--print-address"), (0, ADDRESS + "\n"))
        self.assertEqual(self.main("--socket", str(self.dir / "absent"))[0], 1)
        self.file.write_text("not hex")
        self.assertEqual(self.main("--print-address")[0], 2)
        self.file.unlink()
        self.assertEqual(self.main()[0], 2)


class ControlSocket(unittest.TestCase):
    """The socket protocol, with the replies a real ot-daemon gave (2026-11-30)."""

    def serve(self, *chunks, hang=False):
        path = str(pathlib.Path(tempfile.mkdtemp()) / "s")
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(path)
        server.listen(1)
        got, release = [], threading.Event()

        def run():
            conn, _ = server.accept()
            with conn:
                got.append(conn.recv(4096))
                for c in chunks:
                    conn.sendall(c)
                    time.sleep(0.02)  # replies arrive in pieces
                if hang:
                    release.wait(5)

        t = threading.Thread(target=run, daemon=True)
        t.start()
        self.addCleanup(server.close)
        self.addCleanup(t.join, 5)
        self.addCleanup(release.set)
        return up.Daemon(socket_path=path, timeout_s=0.5), got

    def test_replies_are_read_to_the_end_even_in_pieces(self):
        ctl, got = self.serve(b"disab", b"led\r\nDo", b"ne\r\n> ")
        self.assertEqual(ctl("state"), ["disabled"])
        self.assertEqual(got, [b"state\n"])
        ctl, _ = self.serve(b"Done\r\n> ")
        self.assertEqual(ctl("ipaddr"), [])

    def test_errors_hangs_and_hangups_are_not_ready(self):
        ctl, _ = self.serve(b"Error 23: NotFound\r\n> ")
        self.assertIsNone(up.stored_dataset(ctl))
        for chunks, hang in (((b"leader\r\n",), False), ((b"leader\r\n",), True), ((), False)):
            ctl, _ = self.serve(*chunks, hang=hang)
            with self.assertRaises(up.NotReady):
                ctl("state")

    def test_a_refused_dataset_does_not_show_the_key(self):
        ctl, got = self.serve(b"Error 7: InvalidArgs\r\n> ")
        with self.assertRaises(up.NotReady) as e:
            ctl("dataset set active " + dataset().hex())
        self.assertIn(KEY.hex().encode(), got[0])  # sent on the socket only
        self.assertNotIn(KEY.hex(), str(e.exception))


if __name__ == "__main__":
    unittest.main()
