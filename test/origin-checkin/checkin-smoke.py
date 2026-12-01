#!/usr/bin/env python3
"""Run the real staff CLI against a PTY and fresh native mbedTLS device objects."""

import argparse
import contextlib
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import tempfile
import threading
import time
import tty

UUID = "1de8fc12-8a06-48a5-a776-f8d34ee2067d"
OTHER_UUID = "1922cff9-fc44-4c22-a0a4-d14a050e272d"
EVENT = "488dd485-0ab8-4540-a08e-05eaceb405ff"
TOOL = Path(__file__).resolve().parents[2] / "scripts/origin_checkin.py"


@contextlib.contextmanager
def console(binary, storage, replacement=None, send_reply=os.write):
    master, slave = pty.openpty()
    tty.setraw(slave)
    stopped = threading.Event()
    traffic = []

    def bridge():
        pending = b""
        while not stopped.is_set():
            if not select.select([master], [], [], 0.1)[0]:
                continue
            pending += os.read(master, 512)
            while b"\n" in pending:
                command, pending = pending.split(b"\n", 1)
                reply = subprocess.run([binary, storage], input=command + b"\n", check=True,
                                       capture_output=True).stdout if replacement is None else replacement
                traffic.append((command, reply))
                send_reply(master, reply)

    thread = threading.Thread(target=bridge)
    thread.start()
    try:
        yield os.ttyname(slave), traffic
    finally:
        stopped.set()
        thread.join()
        os.close(slave)
        os.close(master)


def write_fragmented_proof(master, reply):
    os.write(master, b"x" * 512 + b"ORIGIN-REFUSED\n")
    middle = len(reply) // 2
    os.write(master, reply[:middle])
    time.sleep(0.45)  # Longer than the old serial read timeout.
    os.write(master, reply[middle:])


def run(root, *args, expected=None, registry="event.json", event=EVENT, exit_code=1):
    result = subprocess.run([sys.executable, TOOL, "--registry", root / registry, "--event", event,
                             *args], text=True, capture_output=True)
    if expected is None:
        assert result.returncode == 0, result.stderr
    else:
        assert result.returncode == exit_code and expected in result.stderr, result.stderr
    return result.stdout


def enroll(root, port, device_id=UUID, label=1234, **kwargs):
    return run(root, "enroll", "--inventory", root / "inventory.json", "--uuid", device_id,
               "--label", str(label), "--port", port, **kwargs)


def check(binary, root):
    (root / "inventory.json").write_text(json.dumps({UUID: 1234, OTHER_UUID: 2345}), encoding="utf-8")
    first, second, blank = (root / name for name in ("first", "second", "blank"))
    for storage in (first, second, blank):
        storage.mkdir()
    enroll(root, "/not-a-real-port", label=4321, expected="physical label disagrees")
    with console(binary, first, send_reply=write_fragmented_proof) as (port, traffic):
        for invalid_event in ("", "synthetic", "00000000-0000-0000-0000-000000000000"):
            error = {"event": invalid_event, "expected": "expected a non-nil event UUID", "exit_code": 2}
            enroll(root, port, **error)
            run(root, "export", **error)
        assert not (root / "event.json.lock").exists() and not (root / "event.json").exists()
        assert not traffic and not list(first.iterdir())
        assert "Enrolled PDN" in enroll(root, port, event=EVENT.replace("-", "").upper())
    first_command, stale_reply = traffic[0]
    registry = root / "event.json"
    saved_registry = json.loads(registry.read_bytes())
    saved_registry["event"] = EVENT.upper()
    registry.write_text(json.dumps(saved_registry), encoding="utf-8")
    legacy_registry = registry.read_bytes()
    run(root, "export", event=OTHER_UUID, expected="belongs to another event")
    with console(binary, first) as (port, traffic):
        assert "Confirmed existing PDN" in enroll(root, port)
        enroll(root, port, OTHER_UUID, 2345, expected="device refused")
        assert first_command.split()[3] != traffic[0][0].split()[3]
        assert stale_reply.split()[1] == traffic[0][1].split()[1]
        assert len(stale_reply.split()) == 3 and len(stale_reply.split()[1]) == 182
    assert registry.read_bytes() == legacy_registry
    with console(binary, first, stale_reply) as (port, _):
        enroll(root, port, expected="invalid proof of possession")
    with console(binary, second) as (port, _):
        enroll(root, port, registry="other.json")
        enroll(root, port, expected="replacement refused")
    with console(binary, blank) as (port, _):
        enroll(root, port, expected="device refused")
        assert not list(blank.iterdir()), "a known-device check created a key"
    before = (root / "event.json").read_bytes()
    export = json.loads(run(root, "export"))
    assert export["devices"] == saved_registry["devices"]
    assert export["event"] == EVENT
    public = export["devices"][UUID]
    assert public["label"] == 1234 and public["role"] == "PDN"
    public_der = root / "public.der"
    public_der.write_bytes(bytes.fromhex(public["public_key_spki_der_hex"]))
    record = UUID + ":1234:synthetic canonical bytes"
    signature = subprocess.check_output([binary, first, "sign-record", record], text=True)
    (root / "signature.der").write_bytes(bytes.fromhex(signature))
    preimage = root / "preimage.bin"
    domain = b"PDN-ORIGIN-RECORD-V1\0"
    preimage.write_bytes(domain + record.encode())
    verification = ["openssl", "dgst", "-sha256", "-keyform", "DER", "-verify", public_der,
                    "-signature", root / "signature.der", preimage]
    subprocess.run(verification, check=True)
    for changed in (domain + record.encode() + b"!", b"PDN-ORIGIN-CHECKIN-V1\0" + record.encode()):
        preimage.write_bytes(changed)
        assert subprocess.run(verification, capture_output=True).returncode == 1
    payload = first / "key_v1"
    stored = bytearray(payload.read_bytes())
    stored[-1] ^= 1
    payload.write_bytes(stored)
    with console(binary, first) as (port, _):
        enroll(root, port, expected="device refused")
        assert payload.read_bytes() == stored
        payload.unlink()
        enroll(root, port, expected="device refused")
        enroll(root, port, registry="new.json", expected="device refused")
        assert not payload.exists(), "missing enrolled key was silently regenerated"
    assert (root / "event.json").read_bytes() == before
    print("PASS: USB PTY enrollment, fresh-object stability, identity/proof/replacement refusal, public export, record signature and corruption guards")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    arguments = parser.parse_args()
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="pdn-origin-checkin-") as temporary:
        check(arguments.binary.resolve(), Path(temporary))
