"""What the Thread simulation tests share. Runs inside the talos-thread-sim image."""

from __future__ import annotations

import pathlib
import secrets
import signal
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, "/thread")
import talos_thread_up as up  # noqa: E402

STATE = pathlib.Path(tempfile.mkdtemp(prefix="ot-"))


def new_dataset() -> bytes:
    """A complete random operational dataset, as TLVs."""
    def tlv(t: int, value: bytes) -> bytes:
        return bytes([t, len(value)]) + value
    return b"".join([
        tlv(14, bytes.fromhex("0000000000010000")),         # active timestamp 1
        tlv(0, bytes.fromhex("00000f")),                    # channel 15
        tlv(53, bytes.fromhex("000407fff800")),             # channels 11-26
        tlv(2, secrets.token_bytes(8)),                     # extended PAN id
        tlv(up.TLV_MESH_LOCAL, b"\xfd" + secrets.token_bytes(7)),
        tlv(up.TLV_NETWORK_KEY, secrets.token_bytes(16)),
        tlv(3, b"talos-sim"),
        tlv(1, (secrets.randbelow(0xFFFE) + 1).to_bytes(2, "big")),
        tlv(4, secrets.token_bytes(16)),                    # PSKc
        tlv(12, bytes.fromhex("02a0f7f8")),                 # security policy
    ])


class OtDaemon:
    """ot-daemon under a supervisor, as systemd runs it on the Pi: Restart=always, RestartSec=1.

    Exits the test didn't cause are counted and reported, so a restart can't hide a fault.
    """

    RESTART_S = 1.0

    def __init__(self, node_id: int = 1, radio_interface: str = "") -> None:
        """`radio_interface`: where the simulated radio's packets travel (default: loopback)."""
        args = [f"-L{radio_interface}"] if radio_interface else []
        self._radio = "spinel+hdlc+forkpty:///usr/local/bin/ot-rcp?" + "&".join(
            f"forkpty-arg={a}" for a in [*args, str(node_id)])
        self.proc: subprocess.Popen | None = None
        self.unplanned: list[int] = []
        self._lock = threading.Lock()
        self._planned = False
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._supervise, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def _supervise(self) -> None:
        while not self._stop.is_set():
            with self._lock:
                self._planned = False
                self.proc = subprocess.Popen(
                    ["ot-daemon", "-I", "wpan0", "--data-path", str(STATE),
                     "--settings-file", "talos",
                     self._radio],
                    cwd=STATE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            code = self.proc.wait()
            # systemd kills what is left of the service before starting it again.
            subprocess.run(["pkill", "-9", "ot-rcp"], check=False)
            with self._lock:
                if not self._planned and not self._stop.is_set():
                    self.unplanned.append(code)
            self._stop.wait(self.RESTART_S)

    def kill(self, sig: int) -> None:
        """Ends this run; the supervisor starts the next one."""
        with self._lock:
            assert self.proc
            self._planned = True
            self.proc.send_signal(sig)
            ended = self.proc
        ended.wait(timeout=10)

    def unplug(self) -> None:
        """Kills only the radio. ot-daemon must notice and exit by itself."""
        with self._lock:
            assert self.proc
            self._planned = True
            ended = self.proc
        subprocess.run(["pkill", "-9", "ot-rcp"], check=True)
        ended.wait(timeout=30)

    def stop(self) -> None:
        self._stop.set()
        self.kill(signal.SIGTERM)
