## ADDED Requirements

### Requirement: Server verified by public CA and host name

Over HTTPS the FDN SHALL trust the server only when its certificate chains to a CA in the public CA bundle built into ESP-IDF, is valid for the host name in the server address and is within its validity dates. The FDN SHALL hold no pinned key and no other trust setting. A request whose server fails verification SHALL fail at once as untrusted, without retry and before any of its response is used.

#### Scenario: Certificate from a public CA for the host is trusted
- **WHEN** the server presents an unexpired certificate for the configured host name, issued under a CA in the bundle
- **THEN** the FDN trusts the server and the request proceeds

#### Scenario: Certificate for another host is not trusted
- **WHEN** the server presents a public CA certificate valid for another host name
- **THEN** the request fails at once as untrusted, with no second attempt

#### Scenario: Self-signed or expired certificate is not trusted
- **WHEN** the server presents a self-signed certificate, or one past its expiry date
- **THEN** the request fails at once as untrusted

### Requirement: Plain HTTP is never used

The FDN SHALL send a request only to a server address starting with `https://`. Any other address, including one with no scheme, SHALL make every request fail at once as untrusted, before the radio joins Wi-Fi and with no network traffic. No response carries a trust verdict of its own: each was verified or its request failed.

#### Scenario: http address sends nothing
- **WHEN** an FDN configured with the server address `http://localhost:3000` requests a player lookup
- **THEN** the request fails at once as untrusted, the radio stays on ESP-NOW and nothing is sent

#### Scenario: Address without a scheme sends nothing
- **WHEN** an FDN is built with a server address that has no scheme
- **THEN** the FDN does not add one and every request fails at once as untrusted

### Requirement: Redirects refused

The FDN SHALL follow no redirect, since one could lead away from `https://`: an answer with a `3xx` status SHALL fail the request.

#### Scenario: Redirect fails the request
- **WHEN** the server answers a request with a `302` redirect
- **THEN** the FDN does not follow it and the request fails

### Requirement: Clock set before the first TLS connection

The FDN SHALL start no TLS connection until its wall clock is set (2025 or later), since certificate dates are checked against it. A request SHALL wait at most `10000 ms` with Wi-Fi up for the clock and then fail, not as untrusted.

#### Scenario: No clock, no TLS request
- **WHEN** the desk requests a player lookup after a cold boot and SNTP has not set the clock
- **THEN** no TLS connection is made and the request fails after the wait

#### Scenario: Clock set, request proceeds
- **WHEN** SNTP sets the clock while a request waits
- **THEN** the request is sent at once

### Requirement: Player lookup uses verified HTTPS

The optional FDN registration desk SHALL use the verified HTTPS client and configured server address for player lookup.

#### Scenario: Untrusted lookup response is not used
- **WHEN** the desk requests a lookup and server certificate verification fails
- **THEN** the request fails and the desk uses no player data from that response

### Requirement: Simulator makes no trusted request

The native simulator SHALL make no HTTPS request and SHALL treat no response as coming from a verified server. The rule for which addresses may be sent to and the clock hold SHALL be testable without a network.

#### Scenario: Simulator response is never trusted
- **WHEN** the native simulator runs
- **THEN** any player lookup is handled by a local fixture and no request leaves the simulator
