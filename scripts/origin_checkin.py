#!/usr/bin/env python3
"""Staffed, local-only PDN key enrollment. No device or registry network access."""

import argparse
import contextlib
import fcntl
import json
import os
from pathlib import Path
import secrets
import select
import stat
import sys
import tempfile
import time
import uuid

import serial
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

PROOF_DOMAIN = b"PDN-ORIGIN-CHECKIN-V1\0"
MAX_RESPONSE_LINE_BYTES = 512


def read_json(path):
    def unique_pairs(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError(f"duplicate JSON key: {key}")
            result[key] = value
        return result

    with path.open(encoding="utf-8") as stream:
        return json.load(stream, object_pairs_hook=unique_pairs)


def inventory_label(path, inventory_id, label):
    if inventory_id.int == 0 or not 1 <= label <= 9999:
        raise ValueError("expected a permanent non-nil inventory UUID and label 1–9999")
    inventory = read_json(path)
    if not isinstance(inventory, dict):
        raise ValueError("inventory must be a UUID-to-label object")
    if type(inventory.get(str(inventory_id))) is not int or inventory[str(inventory_id)] != label:
        raise ValueError("physical label disagrees with inventory UUID")
    if sum(value == label for value in inventory.values()) != 1:
        raise ValueError("physical label is ambiguous in inventory")


@contextlib.contextmanager
def registry_lock(path):
    directory = path.parent.stat()
    if directory.st_uid != os.geteuid() or stat.S_IMODE(directory.st_mode) & 0o077:
        raise ValueError("registry directory must be owned by staff and private (0700)")
    with path.with_name(path.name + ".lock").open("a", encoding="utf-8") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield


def load_registry(path, event):
    try:
        registry = read_json(path)
    except FileNotFoundError:
        return {"event": event, "devices": {}}
    if not isinstance(registry, dict) or not isinstance(registry.get("devices"), dict):
        raise ValueError("registry is malformed or belongs to another event")
    try:
        stored_event = canonical_event_uuid(registry["event"])
    except (KeyError, AttributeError, TypeError, ValueError) as error:
        raise ValueError("registry is malformed or belongs to another event") from error
    if stored_event != event:
        raise ValueError("registry is malformed or belongs to another event")
    registry["event"] = stored_event
    return registry


def save_registry(path, registry):
    fd, name = tempfile.mkstemp(prefix=".origin-checkin-", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as output:
            json.dump(registry, output, indent=2, sort_keys=True)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
        os.replace(name, path)
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        Path(name).unlink(missing_ok=True)


def response_lines(link, deadline):
    line = bytearray()
    overflowed = False
    while (remaining := deadline - time.monotonic()) > 0:
        if not select.select([link], [], [], remaining)[0]:
            return
        for byte in link.read(MAX_RESPONSE_LINE_BYTES):
            if byte == ord("\n"):
                if not overflowed:
                    yield line.strip()
                line.clear()
                overflowed = False
            elif len(line) < MAX_RESPONSE_LINE_BYTES:
                line.append(byte)
            else:
                # A suffix of an overlong log line is not a new response.
                overflowed = True


def request_proof(port, inventory_id, label, challenge, known):
    mode = "known" if known else "new"
    command = f"ORIGIN-CHECKIN {inventory_id.hex} {label} {challenge.hex()} {mode}\n"
    with serial.Serial(port, 115200, timeout=0, write_timeout=2, exclusive=True) as link:
        link.reset_input_buffer()
        link.write(command.encode("ascii"))
        for response in response_lines(link, time.monotonic() + 8):
            if response == b"ORIGIN-REFUSED":
                raise ValueError("device refused: check identity, storage, and prior enrollment")
            if response.startswith(b"ORIGIN-PROOF "):
                parts = response.split()
                if len(parts) != 3 or len(parts[1]) != 182 or not 16 <= len(parts[2]) <= 144:
                    raise ValueError("invalid public check-in response")
                return bytes.fromhex(parts[1].decode("ascii")), bytes.fromhex(parts[2].decode("ascii"))
    raise ValueError("no public check-in response from the selected USB connection")


def verify_proof(public_der, signature, inventory_id, label, challenge):
    key = serialization.load_der_public_key(public_der)
    if not isinstance(key, ec.EllipticCurvePublicKey) or not isinstance(key.curve, ec.SECP256R1):
        raise ValueError("expected a P-256 public key")
    canonical = key.public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    if canonical != public_der:
        raise ValueError("noncanonical public key")
    try:
        key.verify(signature, PROOF_DOMAIN + inventory_id.bytes + label.to_bytes(2, "big") + challenge,
                   ec.ECDSA(hashes.SHA256()))
    except InvalidSignature as error:
        raise ValueError("invalid proof of possession for the current challenge and inventory identity") from error


def enroll(args):
    inventory_label(args.inventory, args.uuid, args.label)
    with registry_lock(args.registry):
        registry = load_registry(args.registry, args.event)
        devices = registry["devices"]
        identity = str(args.uuid)
        existing = devices.get(identity)
        if existing is not None and (existing.get("role") != "PDN" or existing.get("label") != args.label):
            raise ValueError("bound inventory identity has a different label or role")
        if any(device_id != identity and entry.get("label") == args.label for device_id, entry in devices.items()):
            raise ValueError("physical label is already bound to a different inventory UUID")
        challenge = secrets.token_bytes(32)
        public_der, signature = request_proof(args.port, args.uuid, args.label, challenge, existing is not None)
        verify_proof(public_der, signature, args.uuid, args.label, challenge)
        entry = {"role": "PDN", "label": args.label, "public_key_spki_der_hex": public_der.hex()}
        if existing is not None:
            if existing != entry:
                raise ValueError("device key differs from the enrolled key; replacement refused")
            print(f"Confirmed existing PDN {identity} (label {args.label})")
            return
        if any(other.get("public_key_spki_der_hex") == public_der.hex() for other in devices.values()):
            raise ValueError("this signing key is already bound to a different inventory UUID")
        devices[identity] = entry
        save_registry(args.registry, registry)
        print(f"Enrolled PDN {identity} (label {args.label})")


def canonical_event_uuid(value):
    event = uuid.UUID(value)
    if event.int == 0:
        raise ValueError("expected a non-nil event UUID")
    return str(event)


def event_uuid(value):
    try:
        return canonical_event_uuid(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected a non-nil event UUID") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--registry", type=Path, required=True)
    parser.add_argument("--event", type=event_uuid, required=True)
    commands = parser.add_subparsers(dest="command", required=True)
    enrollment = commands.add_parser("enroll", help="bind or confirm one physically checked PDN")
    enrollment.add_argument("--inventory", type=Path, required=True)
    enrollment.add_argument("--uuid", type=uuid.UUID, required=True)
    enrollment.add_argument("--label", type=int, required=True)
    enrollment.add_argument("--port", required=True)
    commands.add_parser("export", help="emit the public event mapping for out-of-band distribution")
    args = parser.parse_args()
    try:
        if args.command == "enroll":
            enroll(args)
        else:
            with registry_lock(args.registry):
                if not args.registry.is_file():
                    raise ValueError("no enrolled event registry to export")
                print(json.dumps(load_registry(args.registry, args.event), indent=2, sort_keys=True))
    except (OSError, ValueError, TypeError, AttributeError) as error:
        print(f"Check-in refused: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
