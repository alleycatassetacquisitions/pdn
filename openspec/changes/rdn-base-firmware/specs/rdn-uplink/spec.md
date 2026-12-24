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

While connected an RDN SHALL publish an `alleycat.rdn.RdnStatus` protobuf message (`lib/alleycat-server/proto/rdn-status.proto`), retained, to `mc/rdn/status/{id}/pb` at the interval its config sets (5 s by default). It SHALL carry the node's role, parent, depth, child count, parent signal, path from the root down, freeze and pin state, wired state, uptime, boot count, firmware commit, MAC, registry size, record forwarding counters and the version of the config it runs (see `rdn-record-forwarding`). The message's load block is defined but not yet filled. A report that fails to encode SHALL NOT be published.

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
An RDN SHALL subscribe to `mc/rdn/desired/device/{id}/config` on every broker connection. The payload is a retained `alleycat.rdn.RdnConfig` protobuf message (`lib/alleycat-server/proto/rdn-config.proto`). The RDN SHALL apply whatever arrives without a restart and without comparing versions. A setting the message leaves out SHALL keep the value the node runs; a setting never given SHALL be the firmware default (4 children, 3 hops deep, a status report every 5 s, not frozen, not pinned, no event). A setting is undone by naming it with `false`, `0` or an all-zero event id. An empty payload SHALL put every setting back to its default. A value out of range SHALL be clamped to the nearest allowed value; a pinned parent that is not a valid node id SHALL be no pin. A payload that does not decode SHALL leave the running config unchanged. The RDN SHALL keep the settings it runs across restarts and run on them until the broker delivers a message, and SHALL NOT rewrite storage for a message that changes nothing.

The config currently takes effect on: the freeze, the pinned parent, the child limit and depth limit used in choosing a parent, the status report interval and the active event. The time server, hello interval, record rate limit, log level and game rules version are held and not yet acted on.

#### Scenario: A setting left out keeps its value
- **WHEN** an RDN frozen by its config receives a config that does not name `frozen`
- **THEN** the RDN stays frozen

#### Scenario: A node restarts out of the broker's reach
- **WHEN** an RDN that applied a config restarts with no broker session
- **THEN** it runs on that config from boot

#### Scenario: A malformed config
- **WHEN** a payload that is not an `RdnConfig` arrives on the config topic
- **THEN** the RDN keeps its running config and stores nothing
