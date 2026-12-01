# Staffed event check-in for PDN origin keys

Firmware permits origin-key creation through local USB only; it does not authenticate a staff member. At the supervised desk, match the physical PDN label to its permanent UUID in trusted inventory and connect that unit directly by USB. Close other serial monitors. Never commission from an advertisement, player PIN, unverified cable or factory flash. No FDN or server write is part of check-in.

On a trusted Linux desk with Python 3, pyserial and cryptography, prepare a staff-owned directory with mode `0700`. Put a trusted read-only inventory snapshot in it, a JSON object mapping canonical inventory UUID strings to their numeric printed labels. Use the inventory UUID already assigned to the unit, not one generated for this event or derived from the MAC or label. The following commands use synthetic identifiers and paths:

```sh
event=ac362961-d2ce-4f6e-a158-bc45ac962930
python3 scripts/origin_checkin.py --registry "$desk/event.json" --event "$event" enroll \
  --inventory "$desk/inventory.json" --uuid 1de8fc12-8a06-48a5-a776-f8d34ee2067d \
  --label 1234 --port /dev/ttyACM0
python3 scripts/origin_checkin.py --registry "$desk/event.json" --event "$event" export
```

The desk generates a fresh challenge, checks proof of possession over USB, then saves the PDN role, UUID, label and public key. Repeat check-in confirms the existing entry without changing it. A mismatch or unresponsive unit is a refusal, not permission to clear NVS or edit the existing binding. Keep the registry under the authorized desk operator's control. Hand the exported JSON to the NDN operator or auditor via the existing trusted out-of-band channel and authenticate that copy there; the JSON is public, not self-authenticating. Use event-scoped registries and the correct trusted inventory snapshot. No anonymous enrollment or lookup of advertised radio keys is supported. Rotation/replacement requires an explicit separate operations procedure; this tool does not provide one.

## Integrator handoff

- `src/pdn/checkin/esp32-origin-key.hpp`: `OriginCheckin::deviceKey()` is the single PDN-main-task entry. `getIdentity(Identity&)` supplies the checked-in inventory UUID and label. `signRecord(bytes, length, Signature&)` returns a DER P-256 ECDSA signature over SHA-256 of `PDN-ORIGIN-RECORD-V1` followed by one NUL byte and the supplied canonical record **and context** bytes. Include the bound origin identity in the existing signed context. Treat a false return as no signature; never send a substitute signature or create a key while sending. This API does not define the record or receipt wire layout.
- At check-in, the existing USB Serial/JTAG console accepts `ORIGIN-CHECKIN UUID_HEX LABEL CHALLENGE_HEX new|known`. The only output is `ORIGIN-PROOF SPKI_DER_HEX SIGNATURE_DER_HEX` or `ORIGIN-REFUSED`. The proof covers `PDN-ORIGIN-CHECKIN-V1` + NUL, the 16 UUID bytes, the label as two big-endian bytes and the fresh 32-byte challenge. `known` cannot initialize storage. `new` can initialize empty storage or confirm the same locally bound identity; it never replaces it. No radio handler is attached to this command.
- The UUID/label and private key live under the device's `pdn_origin` NVS namespace, not in firmware, logs or check-in exports. A commit guard detects mismatched/corrupt or partially written storage and prevents automatic regeneration. A complete erase cannot be detected by the erased unit itself; the separate desk registry refuses a new key for that UUID. Use a trusted station, supervised USB access, trusted firmware, and the platform's production flash/debug protections. This patch does **not** enable encrypted NVS, secure boot, flash encryption, JTAG lockout or core-dump confidentiality; anyone who can read raw flash, inspect live memory or replace firmware may compromise the key. Preserve these existing controls and do not distribute raw flash or dumps. Use the ESP-IDF entropy source with the device's ESP-NOW/Wi-Fi initialization active; this has not been assessed on hardware.
- The firmware refuses check-in and record signing until the ESP-NOW radio is ready, so the ESP-IDF RNG has its radio entropy source. If check-in is refused while an HTTP operation owns the radio, retry only after it returns to ESP-NOW.
- Archive the exact signed record, the exact signed receipt, and immutable references to the authenticated event-scoped PDN binding and independently authorized NDN public key **and MAC**. The receipt does not carry that key or MAC. See the [custody threat model](custody-threat-model.md) for authority limits and archival requirements.
- A staffed tuple does not prove storage provenance, a prior route or an exact stored offer. If programmed shared NVS or an occupied tail lacks the supported raw seal, the PDN does not open shared NVS and cannot enroll. For missing provenance, a missing pin with history, or an old artifact/witness disagreement, preserve the original storage for supervised reconciliation. Do not erase, bootstrap over old data, or re-sign an old record. See the [storage contract](../openspec/specs/match-collection/spec.md#storage-and-recovery).

## Focused local check

Use the same mbedTLS source shipped in the installed ESP-IDF SDK for the native Linux check. Build the host `mbedcrypto` target with `ENABLE_TESTING=OFF` and `ENABLE_PROGRAMS=OFF` and link its two bundled accelerators as below. The script uses disposable storage and keys and drives the actual desk CLI through a PTY; there is no electronics or real inventory involved.

```sh
cmake -S "$MBEDTLS_SOURCE" -B "$MBEDTLS_BUILD" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF
cmake --build "$MBEDTLS_BUILD" --target mbedcrypto
c++ -std=c++17 -Wall -Wextra -Werror -Isrc/pdn -I"$MBEDTLS_SOURCE/include" \
  test/origin-checkin/native-console.cpp "$MBEDTLS_BUILD/library/libmbedcrypto.a" \
  "$MBEDTLS_BUILD/3rdparty/everest/libeverest.a" "$MBEDTLS_BUILD/3rdparty/p256-m/libp256m.a" \
  -pthread -o /tmp/pdn-origin-checkin-console
python3 test/origin-checkin/checkin-smoke.py /tmp/pdn-origin-checkin-console
```
