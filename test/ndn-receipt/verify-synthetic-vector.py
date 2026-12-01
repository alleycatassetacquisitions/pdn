"""Verify the synthetic native wire capture using Python 3 and OpenSSL."""

import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def require(condition, description):
    if not condition:
        raise SystemExit(f"FAIL: {description}")


def der_integer(value):
    value = value.lstrip(b"\0") or b"\0"
    if value[0] & 0x80:
        value = b"\0" + value
    return b"\x02" + bytes([len(value)]) + value


def verify_signature(directory, role, key, preimage, signature):
    public_key = directory / "public.der"
    message = directory / "preimage.bin"
    sig = directory / "signature.der"
    public_key.write_bytes(key)
    message.write_bytes(preimage)
    sig.write_bytes(signature)
    subprocess.run([
        "openssl", "dgst", "-sha256", "-keyform", "DER", "-verify", str(public_key),
        "-signature", str(sig), str(message),
    ], check=True)
    print(f"PASS: {role} signature", flush=True)


def main():
    fixture = json.loads(Path(__file__).with_name("synthetic-vector.json").read_text())
    vector = {key: bytes.fromhex(value) for key, value in fixture.items()}
    record = vector["record_wire"]
    ack = vector["receipt_wire"]
    require(len(record) == 248 and len(ack) == 72, "payload sizes")
    require(record[1] == 2 and record[6] == 1, "match kind and PDN role")
    require(record[7:41].hex() == "ac362961d2ce4f6ea158bc45ac962930"
            "af362961d2ce4f6ea158bc45ac9629300029", "synthetic staffed event, device and label")
    origin_preimage = b"PDN-ORIGIN-RECORD-V1\0" + record[1:175]
    require(origin_preimage == vector["record_preimage"], "origin preimage")
    length = record[175]
    require(0 < length <= 72 and record[176:176 + length] == vector["record_signature_der"]
            and not any(record[176 + length:]), "origin DER and padding")
    require(ack[1:6] == record[1:6], "ACK kind and number")
    crc = 0
    for byte in record[63:175]:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ (0x1021 if crc & 0x8000 else 0)) & 0xffff
    require(ack[6:8] == crc.to_bytes(2, "little"), "content CRC-16/XMODEM")
    receipt_preimage = (b"PDN-NDN-SAVED-v2" + bytes.fromhex("020000000002")
                        + hashlib.sha256(record[1:]).digest())
    require(receipt_preimage == vector["receipt_preimage"], "receipt binds exact signed object")
    rs = der_integer(ack[8:40]) + der_integer(ack[40:72])
    receipt_der = b"\x30" + bytes([len(rs)]) + rs
    require(receipt_der == vector["receipt_signature_der"], "receipt signature matches ACK")
    require(vector["pdn_public_spki_der"] != vector["ndn_public_spki_der"], "distinct role keys")
    with tempfile.TemporaryDirectory() as directory:
        verify_signature(Path(directory), "PDN origin", vector["pdn_public_spki_der"],
                         origin_preimage, vector["record_signature_der"])
        verify_signature(Path(directory), "NDN saved receipt", vector["ndn_public_spki_der"],
                         receipt_preimage, receipt_der)
    print("PASS: exact signed object bound to saved receipt")


if __name__ == "__main__":
    main()
