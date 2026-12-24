## ADDED Requirements

### Requirement: One channel

An RDN SHALL keep its access point, its parent link and its peer-to-peer radio on the PDN peer channel at all times, including while it searches for or joins a parent. It SHALL NOT scan any other channel.

#### Scenario: Joining does not leave the peer channel
- **WHEN** an RDN with no parent joins one
- **THEN** every frame it sends and every channel it listens on during the join is the PDN peer channel

### Requirement: Beat

An RDN SHALL broadcast a beat on the peer-to-peer radio at a fixed interval. The beat SHALL carry its node id, its depth, its child count, whether it has a route to a root, whether the topology is frozen, and the node ids on its path to its root, itself first. An RDN SHALL learn its neighbours from the beats it hears and from nothing else. While it is joined to a parent it SHALL accept a beat for that parent's node id only from the radio address it is associated with. It SHALL hold at most one node id for any one radio address at a time, its joined parent's excepted. A join SHALL name the parent's radio address, and SHALL NOT succeed against an access point that only carries the parent's name.

#### Scenario: A neighbour is known without scanning
- **WHEN** an RDN hears another RDN's beat
- **THEN** it knows that node's depth, route and signal without having scanned for it

#### Scenario: A stranger cannot rewrite a joined parent
- **WHEN** a radio that is not a node's parent sends beats under the parent's node id
- **THEN** the node's route and its parent do not change

#### Scenario: A stranger that beats first does not hold an id
- **WHEN** a radio beats under the root's node id before a booting node has heard the root, and goes on doing so
- **THEN** the node still joins the root and keeps its route

#### Scenario: One radio is one candidate
- **WHEN** one radio beats under many node ids in turn
- **THEN** an RDN holds only the id it beat under last

#### Scenario: A stranger cannot take over a parent the node has joined
- **WHEN** a radio lures a node off its parent with roots that cannot be joined, and beats under that parent's node id faster than the parent does
- **THEN** the node keeps a route for at least nine tenths of the next thirty minutes

#### Scenario: Parents that cannot be joined cost little
- **WHEN** one radio beats under fifty node ids in turn as roots, and each join to one fails after three seconds
- **THEN** a node with a working parent keeps a route for at least 95% of the next thirty minutes

### Requirement: Root

An RDN whose wired uplink holds an address SHALL be a root: depth 0, a route, and a path of itself alone. It SHALL hold no parent. When its wired uplink loses its address it SHALL stop advertising a route before its next beat and seek a parent. More than one root MAY exist.

#### Scenario: A cable makes a root
- **WHEN** a joined RDN's wired uplink gains an address
- **THEN** it leaves its parent and advertises depth 0 with a route

#### Scenario: A root that loses its cable stops being one
- **WHEN** a root's wired uplink loses its address
- **THEN** its next beat advertises no route

### Requirement: Parent choice

An RDN that is not a root SHALL join a parent only if that parent advertises a route, was heard within the freshness window, is at or above the signal floor, has room for another child, and has a path that can be extended. It SHALL prefer parents at or above the good-signal level. Among those it SHALL prefer the lowest depth, then the strongest signal. Among parents below the good-signal level it SHALL prefer the strongest signal, then the lowest depth.

#### Scenario: A good root beats a louder relay
- **WHEN** an RDN hears a root at good signal and a depth-1 relay at stronger signal
- **THEN** it joins the root

#### Scenario: A weak root loses to a good relay
- **WHEN** an RDN hears a root below the good-signal level and a depth-1 relay above it
- **THEN** it joins the relay

### Requirement: No loops

An RDN SHALL NOT join a parent whose advertised path contains the RDN's own node id, and SHALL leave a parent whose path contains it in consecutive beats. A single such beat SHALL NOT make it leave. While its parent's path contains it, an RDN SHALL NOT advertise a route.

#### Scenario: A relay cannot join its own descendant
- **WHEN** a relay loses its parent while its child still advertises a route through it
- **THEN** the relay does not join that child

#### Scenario: No route is claimed without a root
- **WHEN** the only root is powered off
- **THEN** within the route grace period no RDN advertises a route, and none is joined to another

### Requirement: Losing a parent

A joined RDN SHALL leave its parent when the parent link drops, when the parent's beats have been silent for the parent-silence time, or when the parent has advertised no route for longer than the route grace period. It SHALL then choose again, and SHALL NOT choose the parent it just lost before the avoid time has passed, except a parent it left for a loop, which it MAY choose as soon as that parent's path no longer contains it. A parent that fails a join SHALL be avoided for longer with each failure in a row, up to a fixed limit, and a successful join SHALL clear that record. An RDN that has recently failed a join SHALL prefer a parent it has joined before, and SHALL wait longer, with each recent failure, before leaving a working parent to try another. While the radio an RDN has joined before is still being heard, the RDN SHALL NOT accept a beat for that node id from any other radio address; once that radio has gone silent another MAY take the id, and SHALL NOT count as joined before.

#### Scenario: An orphan re-joins
- **WHEN** a joined RDN's parent is powered off and another eligible parent is in range
- **THEN** the RDN is joined to the other parent, with a route, within the parent-silence time plus one join

### Requirement: Stability

A joined RDN SHALL leave a working parent for another only for a clear gain: a parent at good signal when its own is not, a shallower parent at good signal, or a parent stronger by the switch margin. While the topology is frozen it SHALL NOT leave a working parent for a better one. A frozen RDN SHALL still replace a parent it has lost.

#### Scenario: Frozen holds a working parent
- **WHEN** a frozen RDN comes within good range of a shallower parent
- **THEN** it stays with its parent

#### Scenario: Frozen does not strand an orphan
- **WHEN** a frozen RDN's parent is powered off
- **THEN** the RDN joins another eligible parent

### Requirement: Pinned parent

An operator MAY pin an RDN to a named parent. A pinned RDN SHALL join that parent whenever it is eligible, in preference to any other and regardless of the freeze. An RDN whose pinned parent is silent SHALL choose as if unpinned once it has been without a route for the pin fallback time. An RDN whose pinned parent refuses a join SHALL choose as if unpinned at once, SHALL try the pinned parent again no sooner than its avoid time allows, and SHALL keep a route for most of the time meanwhile.

#### Scenario: A dead pin does not strand a node
- **WHEN** a pinned RDN's pinned parent is powered off
- **THEN** after the pin fallback time the RDN joins another eligible parent

#### Scenario: A pinned parent that refuses the join does not strand a node
- **WHEN** a pinned RDN's pinned parent beats and looks eligible but every association to it fails
- **THEN** the RDN joins another eligible parent and keeps a route for at least nine tenths of the following minute

### Requirement: Addressing and forwarding

An RDN with node id `N` SHALL serve its children on `10.77.N.0/24` and SHALL forward their traffic towards its own route, translating addresses. A child SHALL take the address `10.77.P.N` on parent `P`'s network without a DHCP exchange. Node ids SHALL be 2 to 99 and unique among RDNs in range of each other.

#### Scenario: Traffic crosses two wireless hops
- **WHEN** an RDN is joined to a relay that is joined to a root
- **THEN** the RDN's broker session reaches the broker through both

### Requirement: Clock wrap

An RDN SHALL behave the same before, across and after its millisecond clock wraps. It SHALL keep beating, keep its parent, and choose again a parent it avoided before the wrap once the avoid time has passed.

#### Scenario: The tree survives the wrap
- **WHEN** the millisecond clock of every node in a formed tree wraps
- **THEN** every node keeps beating and keeps its route
