## ADDED Requirements

### Requirement: Establish trusted UTC before ordinary PIN lookup

On a fresh boot, ordinary PIN SHALL remain local until the PDN establishes UTC from a signed NDN response to its fresh ESP-NOW challenge. The PDN does not associate with Wi-Fi for this exchange; UTC accuracy and availability without producer backhaul are assumptions about the NDN. HTTPS validates the CA, hostname and certificate dates without redirects. At dispatch and on every continuation or retry, a loss of authenticated UTC terminates the request. `0000` Demo and the optional desk are separate routes; time failure never chooses them.

After the verified TLS handshake, the socket writer rechecks authority before its first and every subsequent application write, including another connection or retry. Previously sent bytes cannot be recalled.

The default build does not provision any time identity. A deployment provisions the NDN's P-256 verification point independently of radio traffic, through the selected device build configuration. Never infer the key from a reply, FDN, record receipt or player identity. No previously trusted time is persisted across boots. Within a boot, the consumer reuses its authenticated clock for up to one hour unless the wall clock diverges from the monotonic projection. The desk may use its own FDN-local SNTP; the FDN context's former clock bytes remain reserved and are never a PDN clock input.

The optional desk continues to refuse cold HTTPS without usable UTC even when SNTP configuration is empty. A venue using desk-local unauthenticated SNTP must provide and protect that clock source; it is never trusted by a PDN.

### Proposed PDN consumer interface (working assumption, not an agreed NDN protocol)

The existing one-byte ESP-NOW packet header carries type 32 for a request and 33 for a reply. The request payload is 32 CSPRNG bytes, renewed per attempt. The 104-byte reply payload is the same challenge, an unsigned 64-bit big-endian Unix millisecond timestamp, and a P-256 ECDSA signature (`r || s`, 32-byte big-endian integers). The signature covers SHA-256 of the ASCII `PDN-NDN-TIME-v1`, a zero terminator, the challenge, and the timestamp bytes. A challenge is outstanding for three seconds at most and is consumed after the first valid response. Other replies, including a correctly signed reply to a previous attempt, do not change UTC. The provisioned verifier, not the source MAC, establishes authenticity. The producer must sign current UTC on receipt of the request; signer time accuracy, key custody, rotation and actual interoperability are not established by this consumer proposal.
