## MODIFIED Requirements

### Requirement: Bounded persistent ring buffer and sequence tracking

Each captured crash SHALL be numbered in sequence starting at `1` and persisted in slot `crash_number mod 10`. The device SHALL retain at most the 10 newest crashes. A pending-record read SHALL start at the oldest retained number above the local watermark and skip missing or invalid records without moving the watermark.

#### Scenario: Eleventh crash overwrites the first slot
- **WHEN** a device captures crash `11`
- **THEN** crash `11` replaces crash `1` in slot `1`, and the pending read considers only retained records above the watermark

### Requirement: USB diagnostic crash-log dump

On every main-loop pass the device SHALL poll USB serial for the case-insensitive command `CRASHLOG`. It SHALL print the device crash count and each retained record, with its reset reason, crashed-boot uptime, available core dump details, and firmware commit hash, regardless of the local watermark.

#### Scenario: Inspect a watchdog crash over USB
- **WHEN** a PDN or FDN captures a watchdog reset and receives `CRASHLOG` over USB
- **THEN** it displays the retained crash record without sending a radio frame or queuing an HTTP request

## REMOVED Requirements

### Requirement: PDN-to-FDN crash collection and FDN server upload
**Reason:** Crash capture and inspection are local; firmware no longer submits crash records over radio or HTTP.
**Migration:** Read retained crash records with `CRASHLOG` over USB.
