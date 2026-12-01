# crash-reporting Specification

## Purpose

Both device types capture abnormal resets at boot and retain a bounded local crash history, visible over USB. No crash HTTP upload or ESP-NOW broadcast advances a reporting mark.

This specification states the required outcomes, invariants, and environmental constraints of crash capture, storage, and reporting.

Terms used throughout:

- **Crash sequence number**: a monotonically increasing 1-based unsigned integer assigned to each captured crash on a device.
- **Historical sent mark**: the previous firmware's `sentSeq`; kept for diagnostics and not advanced. It is not evidence of NDN custody.
- **Crashed-boot uptime**: the elapsed milliseconds the previous boot had run as of its last main-loop pass before the abnormal reset.
- **Core-dump summary**: the post-mortem fault metadata (crashed task name, program counter, and exception cause) written to flash by the platform panic handler prior to reboot.

## Requirements

### Requirement: Crashed-boot uptime preservation across resets

The device SHALL continuously record its current uptime in milliseconds into reset-surviving memory on every main-loop pass alongside a validity marker:

- At the start of boot, before any subsystem initializes, the device SHALL read and clear the validity marker.
- If the validity marker is present, the stored millisecond value SHALL be taken as the crashed-boot uptime for any crash captured on this boot.
- If the validity marker is absent (such as after a cold power-on), the crashed-boot uptime SHALL be `0`.

#### Scenario: Panic restart preserves uptime from last main-loop pass
- **WHEN** a device running for 42,500 ms experiences a panic reset and reboots without losing power
- **THEN** the boot sequence reads a crashed-boot uptime of `42500` ms and clears the marker before the main loop starts

#### Scenario: Cold power-on reports zero crashed-boot uptime
- **WHEN** a device boots from a cold power-on where reset-surviving memory contains uninitialized data
- **THEN** the validity marker check fails and the crashed-boot uptime is `0`

### Requirement: Abnormal reset classification and core-dump extraction

At boot, after non-volatile storage is initialized, the device SHALL inspect the platform reset reason and check whether a core-dump summary is present in flash:

- A crash record SHALL be captured if and only if a core-dump summary is present in flash OR the hardware reset reason is one of: panic, interrupt watchdog, task watchdog, other hardware watchdog, brownout, or CPU lockup.
- Clean resets (power-on, external reset pin, deliberate software restart without a core dump, deep sleep wake, USB reset, or JTAG reset) SHALL NOT produce a crash record.
- When a core-dump summary is present, has a non-empty task name, and carries a valid exception cause, the crash record SHALL include the crashed task name (truncated to at most `15` ASCII characters) and the 32-bit program counter.
- For any captured core-dump summary whose reset reason is not task watchdog, the crash record SHALL also include the 32-bit exception cause (including cause `0`, `IllegalInstruction`). For a task-watchdog reset, the exception cause SHALL be omitted because the saved interrupt frame carries no exception cause.
- Every crash record SHALL include the firmware commit hash (up to `8` ASCII characters, or `"unknown"` when built without commit metadata).
- The device SHALL erase a core-dump image only after the local crash payload is committed. If storage fails, keep the image.

#### Scenario: Deliberate software restart without core dump is ignored
- **WHEN** the device restarts for an OTA firmware switch or deliberate reboot and no core-dump summary exists in flash
- **THEN** no crash record is created and `crash_sequence_number` is unchanged

#### Scenario: Panic with core dump records task, program counter, and cause zero
- **WHEN** the device reboots from an `abort()` panic that wrote a core-dump summary with exception cause `0` (`IllegalInstruction`), program counter `0x42001234`, and task `"main"`
- **THEN** a new crash record is persisted containing task `"main"`, program counter `0x42001234`, exception cause `0`, and the core-dump partition is erased

#### Scenario: Task watchdog reset omits exception cause
- **WHEN** the device reboots from a task-watchdog reset with a core-dump summary for task `"loopTask"` at program counter `0x42005678`
- **THEN** the captured crash record includes task `"loopTask"` and program counter `0x42005678`, and omits the exception cause

### Requirement: Bounded persistent ring buffer and sequence tracking

Keep the existing `crashlog` namespace, including JSON `rec_0` through `rec_9`, decimal-string indexes, and legacy abbreviated timestamp/reset fields. Replacing a slot after ten newer captures remains the local retention bound; empty, corrupt or reused slots do not count as reported. Recover a matching payload written immediately before a failed `seq` update before appending another record. Do not erase NVS during initialization.

#### Scenario: Eleventh crash overwrites the first slot while preserving monotonic sequence
- **WHEN** a device has already recorded 10 crashes (`1..10`) and captures an 11th crash
- **THEN** crash `11` is written to slot `1`, the local sequence becomes `11`, and `sentSeq` is unchanged

Crash timestamps are previous-boot uptime, not UTC occurrence time. PDNs can send retained crashes over ESP-NOW to the NDN. Only a verified saved receipt advances the independent `ndnSaved` mark; it does not alter the ten-record retention limit or historical `sentSeq`. The FDN's own crash history stays local.

### Requirement: USB diagnostic crash-log dump

On every main-loop pass, the device SHALL poll the USB diagnostic serial interface for the case-insensitive line command `CRASHLOG`:

- `CRASHLOG` SHALL print a local history and distinguish entries at or below the historical sent mark from newer local records.

#### Scenario: Bench operator sends CRASHLOG over USB serial
- **WHEN** `CRASHLOG` is received on the USB diagnostic serial interface of a device with stored crash records
- **THEN** the device prints the local crash count and each retained crash record
