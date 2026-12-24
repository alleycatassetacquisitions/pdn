#pragma once

// The RDN's state machines. The backhaul is the app the device mounts through its
// AppConfig; the uplink is ticked beside it by RDN::loop. State ids are distinct
// across every machine on the device, so each app numbers its states up from its
// own id.
constexpr int BACKHAUL_APP_ID = 100;
constexpr int UPLINK_APP_ID = 110;
