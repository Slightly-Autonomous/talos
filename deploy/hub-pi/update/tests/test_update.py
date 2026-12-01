import hashlib
import io
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
import talos_update as tu  # noqa: E402

OLD, NEW = "a" * 40, "b" * 40


class PowerCut(BaseException):
    """Not an Exception: no handler in the updater may catch it, as none can catch a power cut."""


class FakePi(tu.System):
    """The hub runs whatever `current` pointed at when it last started."""

    def __init__(self, root):
        super().__init__()
        self.root, self.steps, self.cut_before = root, [], None
        self.running, self.time, self.db, self.free = None, 0.0, True, 10**12
        self.problems = {OLD: [], NEW: []}
        self.blockers, self.seq, self.seq_of_new = [], 7, 7
        self.dead, self.data_error, self.restart_error = set(), None, None
        self.checked = []

    def step(self, name):
        if self.cut_before is not None and len(self.steps) == self.cut_before:
            raise PowerCut(name)
        self.steps.append(name)

    def start_hub(self):
        link = self.root / "current"
        self.running = os.readlink(link).rsplit("/", 1)[1] if link.is_symlink() else None

    def restart_hub(self):
        if self.restart_error:
            error, self.restart_error = self.restart_error, None
            raise error
        self.start_hub()

    def health(self):
        if self.running is None or self.running in self.dead:
            return None
        return {"buildId": self.running, "problems": self.problems[self.running],
                "updateBlockers": self.blockers,
                "journalSeq": str(self.seq_of_new if self.running == NEW else self.seq)}

    def has_database(self):
        return self.db

    def check_data(self, binary):
        self.checked.append(binary)
        if self.data_error:
            raise tu.Refused(self.data_error)

    def free_bytes(self):
        return self.free

    def database_bytes(self):
        return 1000

    def now(self):
        return self.time

    def sleep(self, seconds):
        self.time += seconds


class UpdateTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.fresh(pathlib.Path(tmp.name) / "0")

    def fresh(self, base, installed=True):
        self.base, self.root, self.state = base, base / "opt", base / "state"
        for commit in (OLD, NEW):
            release = self.root / "releases" / commit
            release.mkdir(parents=True)
            (release / "talos_hub").write_bytes(commit.encode())
            digest = hashlib.sha256(commit.encode()).hexdigest()
            (release / "SHA256SUMS").write_text(f"{digest}  talos_hub\n")
        self.pi = FakePi(self.root)
        self.said = []
        self.updater = tu.Updater(self.pi, self.root, self.state, say=self.said.append)
        if installed:
            (self.root / "current").symlink_to(f"releases/{OLD}")
            self.pi.start_hub()
        else:
            self.pi.db = False

    def assertInstalled(self, commit):
        self.assertEqual(self.updater.running_release(), commit)
        self.assertEqual(self.pi.running, commit)
        self.assertFalse((self.state / "pending").exists())

    def assertRefused(self, pattern, commit=NEW, **options):
        before = self.updater.running_release()
        with self.assertRaisesRegex(tu.Refused, pattern):
            self.updater.apply(commit, **options)
        self.assertEqual(self.pi.steps, [])  # nothing was touched
        self.assertEqual(self.updater.running_release(), before)

    def test_a_healthy_release_is_installed_and_can_be_changed_back(self):
        self.updater.apply(NEW)
        self.assertInstalled(NEW)
        self.assertGreaterEqual(self.pi.time, 30)  # it watched for the whole settle time
        self.updater.apply(OLD)  # going back passes the same data check
        self.assertInstalled(OLD)
        self.assertEqual([p.parent.name for p in self.pi.checked], [NEW, OLD])
        steps = len(self.pi.steps)
        self.updater.apply(OLD)
        self.assertEqual(len(self.pi.steps), steps)  # already installed: nothing to do

    def power_cut_everywhere(self, installed, prepare, outcomes):
        """Cuts the power before every step, then boots, also with a second cut during recovery."""
        self.fresh(self.base.parent / f"count-{installed}", installed)
        prepare()
        try:
            self.updater.apply(NEW)
        except tu.Failed:
            pass
        total = len(self.pi.steps)
        self.assertGreaterEqual(total, 9)
        seen = set()
        for cut in range(total):
            recovery_cut = 0
            while True:
                with self.subTest(cut=cut, recovery_cut=recovery_cut):
                    self.fresh(self.base.parent / f"{installed}-{cut}-{recovery_cut}", installed)
                    prepare()
                    self.pi.cut_before = cut
                    with self.assertRaises(PowerCut):
                        self.updater.apply(NEW)
                    self.pi.running = None  # power off
                    self.pi.steps, self.pi.cut_before = [], recovery_cut
                    interrupted = False
                    try:
                        self.updater.resolve()
                    except PowerCut:
                        interrupted = True
                        self.pi.cut_before = None
                        self.updater.resolve()  # the next boot
                    self.pi.start_hub()  # systemd starts the hub after resolve
                    now = self.updater.running_release()
                    self.assertIn(now, outcomes)
                    self.assertInstalled(now)
                    seen.add(now)
                    self.pi.dead.clear()
                    self.pi.cut_before = None
                    if now is None:
                        self.pi.db = False
                    self.updater.apply(NEW)  # and the next update works
                    self.assertInstalled(NEW)
                if not interrupted:
                    break
                recovery_cut += 1
        return seen

    def test_a_power_cut_before_any_step_leaves_a_whole_release(self):
        # The last step only syncs the removal, so a cut there finds the update committed.
        seen = self.power_cut_everywhere(True, lambda: None, {OLD, NEW})
        self.assertEqual(seen, {OLD, NEW})

    def test_a_power_cut_while_undoing_a_bad_release_returns_to_the_old_one(self):
        seen = self.power_cut_everywhere(True, lambda: self.pi.dead.add(NEW), {OLD})
        self.assertEqual(seen, {OLD})

    def test_a_power_cut_during_the_first_install(self):
        seen = self.power_cut_everywhere(False, lambda: None, {None, NEW})
        self.assertEqual(seen, {None, NEW})

    def test_a_killed_updater_is_undone_without_a_reboot(self):
        self.updater.apply(NEW)
        total = len(self.pi.steps)
        for cut in range(total):
            with self.subTest(cut=cut):
                self.fresh(self.base.parent / f"killed-{cut}")
                self.pi.cut_before = cut
                with self.assertRaises(PowerCut):
                    self.updater.apply(NEW)
                self.pi.cut_before = None
                self.updater.resolve(restart=True)  # ExecStopPost; the hub never stopped
                self.assertInstalled(self.updater.running_release())

    def test_bad_releases_are_undone(self):
        def new_problem():
            self.pi.problems[NEW] = ["config_not_applied"]

        def lost_entries():
            self.pi.seq_of_new = 6

        def will_not_start():
            self.pi.restart_error = subprocess.CalledProcessError(1, "systemctl")

        for i, (break_it, why) in enumerate([
                (lambda: self.pi.dead.add(NEW), "never answered"),
                (new_problem, "config_not_applied"), (lost_entries, "lost journal"),
                (will_not_start, "CalledProcessError")]):
            with self.subTest(why=why):
                self.fresh(self.base.parent / f"bad-{i}")
                break_it()
                with self.assertRaisesRegex(tu.Failed, why):
                    self.updater.apply(NEW)
                self.assertInstalled(OLD)

    def test_a_release_that_keeps_crashing_is_undone(self):
        real = self.pi.health
        self.pi.health = lambda: None if self.pi.running == NEW and self.pi.time % 20 < 2 else real()
        with self.assertRaises(tu.Failed):
            self.updater.apply(NEW)
        self.assertInstalled(OLD)

    def test_a_problem_that_was_there_before_does_not_block_a_fix(self):
        self.pi.problems = {OLD: ["radio_interface_missing"], NEW: ["radio_interface_missing"]}
        self.updater.apply(NEW)
        self.assertInstalled(NEW)

    def test_if_the_old_release_cannot_restart_the_record_stays_for_the_next_boot(self):
        self.pi.dead.add(NEW)
        calls = []
        real = self.pi.restart_hub

        def restart():
            calls.append(1)
            if len(calls) == 2:
                raise subprocess.CalledProcessError(1, "systemctl")
            real()
        self.pi.restart_hub = restart
        with self.assertRaises(subprocess.CalledProcessError):
            self.updater.apply(NEW)
        self.assertTrue((self.state / "pending").exists())
        self.updater.resolve()
        self.pi.start_hub()
        self.assertInstalled(OLD)

    def test_refusals_change_nothing(self):
        release = self.root / "releases" / NEW
        self.assertRefused("full commit", commit="bbbb")
        self.assertRefused("full commit", commit="../" * 13 + "x")
        self.assertRefused("not staged", commit="c" * 40)
        self.pi.blockers = ["commands_active"]
        self.assertRefused("busy: commands_active")
        self.pi.blockers = []
        self.pi.data_error = "unknown entry"
        self.assertRefused("unknown entry")
        self.pi.data_error = None
        self.pi.free = 10
        self.assertRefused("disk space")
        self.pi.free = 10**12
        self.pi.db = False
        self.assertRefused("database is missing")
        self.pi.db = True
        self.pi.running = NEW
        self.assertRefused("not the installed release")
        self.pi.running = None
        self.assertRefused("doesn't answer")
        self.pi.start_hub()
        (release / "UNTESTED").touch()
        self.assertRefused("skipped its tests")
        (release / "UNTESTED").unlink()
        (release / "extra.service").touch()
        self.assertRefused("extra.service")
        (release / "extra.service").unlink()
        (release / "talos_hub").write_bytes(b"changed")
        self.assertRefused("does not match")
        (release / "talos_hub").unlink()
        (release / "talos_hub").symlink_to("/bin/sh")
        self.assertRefused("not a plain file")

    def test_a_hub_that_is_down_can_be_replaced_on_request(self):
        self.pi.dead.add(OLD)
        self.updater.apply(NEW, hub_down=True)
        self.assertInstalled(NEW)

    def test_staging_stores_a_whole_verified_release_or_nothing(self):
        commit, data = "d" * 40, b"new hub" * 1000
        digest = hashlib.sha256(data).hexdigest()
        releases = self.root / "releases"

        def refused(pattern, *args):
            with self.assertRaisesRegex(tu.Refused, pattern):
                self.updater.stage(*args)
            self.assertEqual(sorted(p.name for p in releases.iterdir()), [OLD, NEW])

        refused("full commit", "../../etc", digest, io.BytesIO(data))
        refused("does not match", commit, digest, io.BytesIO(data[:-1]))  # a cut-off upload
        refused("different build", NEW, digest, io.BytesIO(data))
        (releases / ".partial-left-by-a-power-cut").mkdir()
        self.updater.stage(commit, digest, io.BytesIO(data))
        self.assertEqual(sorted(p.name for p in releases.iterdir()), [OLD, NEW, commit])
        self.assertTrue(os.access(releases / commit / "talos_hub", os.X_OK))
        self.assertEqual(self.updater.running_release(), OLD)  # staging doesn't switch
        self.updater.stage(commit, digest, io.BytesIO(b""))  # the same one again
        self.updater._verify_release(commit)

    def test_one_update_at_a_time(self):
        with self.updater._lock(wait=False):
            with self.assertRaisesRegex(tu.Refused, "another update"):
                tu.Updater(self.pi, self.root, self.state).apply(NEW)

    def test_what_cannot_be_understood_is_left_for_a_person(self):
        self.state.mkdir()
        for text in ("", "[]", "{}", '{"from": "../x", "to": "%s"}' % NEW, '{"from": 1, "to": 2}'):
            with self.subTest(text=text):
                (self.state / "pending").write_text(text)
                with self.assertRaises(tu.NeedsPerson):
                    self.updater.resolve()
                self.assertEqual((self.state / "pending").read_text(), text)
                self.assertEqual(self.updater.running_release(), OLD)
        (self.state / "pending").write_text('{"from": "%s", "to": "%s"}' % ("c" * 40, NEW))
        with self.assertRaisesRegex(tu.NeedsPerson, "missing"):
            self.updater.resolve()
        self.assertEqual(self.updater.running_release(), OLD)

    def test_another_programs_words_cannot_control_the_terminal(self):
        self.assertEqual(tu.printable("bad\x1b[2J\nline"), "bad [2J line")


if __name__ == "__main__":
    unittest.main()
