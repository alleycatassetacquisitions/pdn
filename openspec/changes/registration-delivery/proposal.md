## Why

Ordinary PIN entry uses the registration service directly. After a power loss, a PDN cannot assume its local UTC is current enough to validate an HTTPS certificate. A peer's clock or an unsigned network timestamp cannot establish that trust.

## What Changes

- The PDN and optional FDN desk verify the registration server against ESP-IDF's public CA bundle, including host name and certificate dates. They reject non-HTTPS addresses and redirects.
- Ordinary PDN PIN waits for authenticated UTC from a proposed NDN exchange using a per-attempt challenge and an independently provisioned time-verification key. A still-trusted clock is reused. The default build has no time key, and fails closed for ordinary PIN when no trusted clock exists.
- The desk may use local SNTP for its own HTTPS lookups. It no longer advertises UTC; legacy FDN context bytes are ignored by the PDN.
- `0000` Demo and offline play do not depend on network time. The separate staffed desk change uses wristband lookup only when chosen.

## Non-goals

NDN firmware, a registration-service deployment change, production key provisioning, band-reader hardware, and FDN record upload or custody.

## Roll-out gate

Local tests can exercise the PDN consumer with synthetic public vectors. Production use needs an interoperable time producer with trustworthy UTC and a separately provisioned verification key. No production compatibility is asserted by this change.

## Capabilities

New: `pdn-pin-time`, `fdn-server-trust`. Updated: `http-date-clock-sync` (desk-local SNTP only).
