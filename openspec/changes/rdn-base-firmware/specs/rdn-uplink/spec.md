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

While connected an RDN SHALL publish an `alleycat.rdn.RdnStatus` protobuf message (`lib/alleycat-server/proto/rdn-status.proto`), retained, to `mc/rdn/status/{id}/pb` at a fixed interval. It SHALL carry the node's role, parent, depth, child count, parent signal, path from the root down, freeze and pin state, wired state, uptime, boot count, firmware commit, MAC, registry size and record forwarding counters (see `rdn-record-forwarding`). The message's load block is defined but not yet filled. A report that fails to encode SHALL NOT be published.

#### Scenario: Staff can see where a node sits in the tree
- **WHEN** a connected RDN is joined to a parent
- **THEN** its status report names that parent, its depth and its path from the root

### Requirement: Commands

An RDN SHALL subscribe to `mc/rdn/cmd/{id}/#` and `mc/rdn/cmd/all/#` on every broker connection and SHALL act on these actions: `freeze` (payload `1`, `true` or `on` freezes the topology; anything else releases it), `pin` (payload a parent node id; `0` clears it) and `reboot`. It SHALL ignore a command addressed to another node, and SHALL ignore any command delivered as a retained message. An RDN SHALL NOT publish to any `cmd` topic.

#### Scenario: A command for another node is ignored
- **WHEN** a `reboot` is published to another node's command topic
- **THEN** this RDN does not restart

#### Scenario: A retained command is not replayed
- **WHEN** a retained `reboot` sits on `mc/rdn/cmd/all/reboot` and an RDN connects
- **THEN** the RDN does not restart

### Requirement: Registry and event

An RDN SHALL subscribe to `mc/rdn/desired/event` and `mc/rdn/desired/registry/#` on every broker connection. The event payload is the active event's UUID; an empty or unparsable payload clears it. A registry payload on `…/registry/{pdn_mac}` is a JSON object with `inventory` (UUID), `label` (1 to 9999) and `key` (130 hex digits, an uncompressed P-256 point); an empty payload removes that PDN. A malformed registry message SHALL leave any existing entry for that PDN unchanged. An RDN SHALL hold a bounded number of entries and refuse new PDNs past it.

#### Scenario: A PDN registered during the event is accepted
- **WHEN** Mission Control publishes a registry entry for a new PDN while RDNs are connected
- **THEN** each connected RDN holds that entry without restarting
