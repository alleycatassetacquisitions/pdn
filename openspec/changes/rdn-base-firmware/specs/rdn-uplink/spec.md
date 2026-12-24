## ADDED Requirements

### Requirement: Session follows the route

An RDN SHALL hold a broker session only while it has a route to a root. When its route changes to a different path it SHALL close the session and open a new one on the new path without waiting for the old one to time out. When it only loses the broker and keeps its route, it SHALL keep the session and let it reconnect. No broker session work SHALL hold up the RDN's beats.

#### Scenario: No route, no session
- **WHEN** an RDN has no route
- **THEN** it opens no broker session

#### Scenario: A new parent reopens the session
- **WHEN** a joined RDN moves to another parent
- **THEN** it closes its session and opens one over the new parent

#### Scenario: A broker restart keeps the session
- **WHEN** the broker drops a connected RDN whose route has not changed
- **THEN** the RDN reconnects the same session

#### Scenario: A stuck connection does not stop the beats
- **WHEN** the path to the broker stops carrying traffic while the session is open
- **THEN** the RDN goes on beating at its beat interval

### Requirement: Presence

On every broker connection an RDN SHALL publish `online`, retained, to `mc/rdn/status/{id}`, and its session's Last Will SHALL be `offline`, retained, on the same topic. `{id}` is the node id as two digits.

#### Scenario: An RDN that loses power reads offline
- **WHEN** a connected RDN loses power
- **THEN** the broker publishes `offline` on its status topic

### Requirement: Status report

While connected an RDN SHALL publish an `alleycat.rdn.RdnStatus` protobuf message (`lib/alleycat-server/proto/rdn-status.proto`), retained, to `mc/rdn/status/{id}/pb` every 5 s. It SHALL carry the node's role, parent, depth, child count, parent signal, path from the root down, freeze and pin state, wired state, uptime, boot count, firmware commit, MAC, registry size, record forwarding counters and the version of the config it runs (see `rdn-record-forwarding`). A report that fails to encode SHALL NOT be published.

#### Scenario: Staff can see where a node sits in the tree
- **WHEN** a connected RDN is joined to a parent
- **THEN** its status report names that parent, its depth and its path from the root

### Requirement: Commands

An RDN SHALL subscribe to `mc/rdn/cmd/{id}/#` and `mc/rdn/cmd/all/#` on every broker connection and SHALL act on the `reboot` action. The freeze and the pin are settings and arrive in the node's config, not as commands. It SHALL ignore a command addressed to another node, and SHALL ignore any command delivered as a retained message. An RDN SHALL NOT publish to any `cmd` topic.

#### Scenario: A command for another node is ignored
- **WHEN** a `reboot` is published to another node's command topic
- **THEN** this RDN does not restart

#### Scenario: A retained command is not replayed
- **WHEN** a retained `reboot` sits on `mc/rdn/cmd/all/reboot` and an RDN connects
- **THEN** the RDN does not restart

### Requirement: Registry and event

An RDN SHALL subscribe to `mc/rdn/desired/registry/#` on every broker connection. The active event arrives in the node's config. A registry payload on `…/registry/{pdn_mac}` is a JSON object with `inventory` (UUID), `label` (1 to 9999) and `key` (130 hex digits, an uncompressed P-256 point); an empty payload removes that PDN. A malformed registry message SHALL leave any existing entry for that PDN unchanged. An RDN SHALL hold a bounded number of entries and refuse new PDNs past it.

#### Scenario: A PDN registered during the event is accepted
- **WHEN** Mission Control publishes a registry entry for a new PDN while RDNs are connected
- **THEN** each connected RDN holds that entry without restarting

### Requirement: Node config
An RDN SHALL subscribe to `mc/rdn/desired/device/{id}/config` on every broker connection. The payload is a retained `alleycat.rdn.RdnConfig` protobuf message (`lib/alleycat-server/proto/rdn-config.proto`) carrying the config version, the active event, the time server, the freeze and the pinned parent. The message is the whole truth: the RDN SHALL run exactly what the newest message says and SHALL carry nothing over from an earlier one, so a setting at its zero value is off whether or not it was sent. The RDN SHALL apply a message when it arrives, without a restart and without comparing versions. An empty payload SHALL mean no config. An event id that is not 16 bytes or is all zeroes SHALL be no event, and a pinned parent that is not a valid node id SHALL be no pin. A payload that does not decode SHALL leave the running config unchanged. Fields the firmware does not know SHALL be ignored. The RDN SHALL keep the last message it applied across restarts and run on it until the broker delivers one, and SHALL NOT rewrite storage when the same message arrives again.

The child limit (4), the depth limit (3 hops below a root) and the status interval (5 s) are firmware constants, not settings.

#### Scenario: A setting the next message leaves out is off
- **WHEN** an RDN frozen by its config receives a config that does not set `frozen`
- **THEN** the RDN releases the freeze

#### Scenario: A node restarts out of the broker's reach
- **WHEN** an RDN that applied a config restarts with no broker session
- **THEN** it runs on that config from boot

#### Scenario: A malformed config
- **WHEN** a payload that is not an `RdnConfig` arrives on the config topic
- **THEN** the RDN keeps its running config and stores nothing

### Requirement: Time from the time server
An RDN SHALL keep a UTC clock by asking one time server over SNTP, through the tree like any other traffic. The server is the `time_server` of its config, or the address the firmware was built with when the config names none; with neither, the RDN SHALL ask no one. Because the config is kept across restarts, an RDN that has had a config SHALL start asking at boot, before it has a broker session. The RDN SHALL step its clock to each answer, ask again about every 64 s, and ask at once when its route changes. A change of `time_server` SHALL take effect without a restart; a config change that leaves the server the same SHALL NOT restart the client. The RDN SHALL report in its status whether the clock has been set since boot, the seconds since the last answer and the clock itself, and SHALL report no time until the first answer. Nothing handles a server whose time jumps: the server is taken to be right for the whole event.

#### Scenario: A child syncs through its parent
- **WHEN** an RDN two hops from the wired network has a route and a time server
- **THEN** its clock is set and its status reports `time_synced`

#### Scenario: No answer yet
- **WHEN** an RDN has not had an answer from the time server since boot
- **THEN** its status reports `time_synced` false and `utc_ms` 0
