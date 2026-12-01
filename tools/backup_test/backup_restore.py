#!/usr/bin/env python3
"""A real backup and restore, following docs/operations/hub-pi.md. Runs in run.sh's container."""

import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

HUB, ETC, STATE = "/opt/talos/current/talos_hub", pathlib.Path("/etc/talos"), pathlib.Path("/var/lib/talos")
TOKEN, SECRET = "test-owner-token", "00112233445566778899aabbccddeeff"
URL = "http://127.0.0.1:8080"


def expect(ok, what):
    if not ok:
        sys.exit(f"FAILED: {what}")


def run(*command, **kw):
    return subprocess.run([str(c) for c in command], check=True, **kw)


def api(path, body=None):
    request = urllib.request.Request(
        URL + path, data=json.dumps(body).encode() if body else None,
        headers={"Authorization": f"Bearer {TOKEN}", "Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=5) as r:
        return json.load(r)


def start():
    hub = subprocess.Popen(["runuser", "-u", "talos", "--", HUB, "--config", str(ETC / "hub.yaml")],
                           stdout=subprocess.DEVNULL)
    for _ in range(100):
        try:
            api("/v1/health")
            return hub
        except OSError:
            expect(hub.poll() is None, "the hub stopped")
            time.sleep(0.1)
    sys.exit("FAILED: the hub never answered")


def stop(hub):
    hub.terminate()
    hub.wait(timeout=30)


def set_modes():
    run("chown", "-R", "root:talos", ETC)
    run("chmod", "-R", "u=rwX,g=rX,o=", ETC)
    run("chown", "-R", "talos:talos", STATE)
    run("chmod", "-R", "u=rwX,go=", STATE)


def write_config():
    hashed = run(HUB, "hash-token", TOKEN, text=True, capture_output=True).stdout.strip()
    (ETC / "secrets").mkdir(parents=True)
    (ETC / "secrets" / "device-keys.yaml").write_text(
        f"keys:\n  - {{device_id: node-12, key_hex: {SECRET}}}\n")
    (ETC / "hub.yaml").write_text(f"""
role: HUB_ROLE_HUB
listen_host: 127.0.0.1
port: 8080
storage: {{driver: STORAGE_DRIVER_SQLITE, sqlite_path: {STATE}/journal.db}}
auth: AUTH_MODE_LOCAL
property_file: /properties/sample_backyard.yaml
freshness_max_age_ms: 900000
principals:
  - {{id: owner, kind: PRINCIPAL_KIND_HUMAN, max_risk: RISK_CLASS_SECURITY_CRITICAL, token_sha256: {hashed}}}
""")


def main():
    owner = pathlib.Path("/root/owner")  # stands in for the owner's computer
    owner.mkdir(mode=0o700)
    run("age-keygen", "-o", owner / "key", stderr=subprocess.DEVNULL)
    run("age-keygen", "-o", owner / "wrong-key", stderr=subprocess.DEVNULL)
    public = run("age-keygen", "-y", owner / "key", text=True, capture_output=True).stdout
    write_config()
    (ETC / "backup-recipient").write_text(public)
    STATE.mkdir(parents=True)
    set_modes()

    hub = start()
    for mode in ("ARM_MODE_ARMED_HOME", "ARM_MODE_DISARMED", "ARM_MODE_ARMED_AWAY"):
        api("/v1/arm", {"mode": mode})
    saved = api("/v1/journal?after=0&limit=500")["entries"]
    expect(len(saved) >= 3, "the test made no history")
    expect((STATE / "journal.db-wal").stat().st_size > 0, "nothing was in the WAL: not a live backup")

    backup = owner / "hub.tar.age"
    with open(backup, "wb") as f:
        run("python3", "-I", "/system/talos_backup.py", stdout=f)
    raw = backup.read_bytes()
    expect(raw.startswith(b"age-encryption.org/v1\n"), "the backup is not an age file")
    for plain in (SECRET.encode(), b"SQLite format 3", b"sqlite_path"):
        expect(plain not in raw, f"the backup contains {plain!r} unencrypted")
    expect(not list(STATE.glob(".backup-*")), "a temporary copy was left behind")
    api("/v1/arm", {"mode": "ARM_MODE_DISARMED"})  # after the backup: the restore must lose it
    stop(hub)
    print(f"backed up a running hub: {len(raw)} bytes, encrypted, nothing left behind")

    out = owner / "restored.tar"
    wrong = subprocess.run(["age", "--decrypt", "-i", str(owner / "wrong-key"), "-o", str(out),
                            str(backup)], capture_output=True)
    expect(wrong.returncode != 0, "the wrong key opened the backup")
    for name, damaged in (("cut short", raw[:-40]),
                          ("changed", raw[:-40] + bytes([raw[-40] ^ 1]) + raw[-39:])):
        (owner / "damaged").write_bytes(damaged)
        r = subprocess.run(["age", "--decrypt", "-i", str(owner / "key"), str(owner / "damaged")],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        expect(r.returncode != 0, f"a backup that was {name} decrypted without an error")
    print("the wrong key, a cut-off backup and a changed backup were all refused")

    # A new card: nothing of the old one is left.
    shutil.rmtree(ETC)
    shutil.rmtree(STATE)
    STATE.mkdir()
    out.unlink(missing_ok=True)
    run("age", "--decrypt", "-i", owner / "key", "-o", out, backup)
    unpacked = owner / "unpacked"
    with tarfile.open(out) as tar:
        tar.extractall(unpacked, filter="data")
    shutil.copytree(unpacked / "etc-talos", ETC)
    shutil.copy(unpacked / "journal.db", STATE / "journal.db")
    set_modes()
    expect(SECRET in (ETC / "secrets" / "device-keys.yaml").read_text(), "the device key is missing")

    scratch = pathlib.Path("/var/tmp/check")
    scratch.mkdir()
    shutil.chown(scratch, "talos")
    print(run("runuser", "-u", "talos", "--", HUB, "check-data", ETC / "hub.yaml", scratch,
              text=True, capture_output=True).stdout.strip())
    hub = start()
    entries = api("/v1/journal?after=0&limit=500")["entries"]
    expect(entries[:len(saved)] == saved, "the restored history is different")
    expect(api("/v1/state")["armMode"] == "ARM_MODE_ARMED_AWAY", "the arm mode is not the backup's")
    before = len(entries)
    api("/v1/arm", {"mode": "ARM_MODE_DISARMED"})
    expect(len(api("/v1/journal?after=0&limit=500")["entries"]) == before + 1,
           "the restored hub can't record anything new")
    stop(hub)
    print(f"restored: all {len(saved)} entries, the arm mode and the keys; the hub records new entries")


if __name__ == "__main__":
    os.umask(0o077)
    main()
