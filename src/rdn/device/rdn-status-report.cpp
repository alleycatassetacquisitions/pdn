#include "device/rdn-status-report.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include <pb_encode.h>

#include "apps/backhaul/backhaul-states.hpp"
#include "device/drivers/logger.hpp"

#define TAG "RDN_STATUS"

namespace {

alleycat_rdn_RdnStatus_Role roleOf(int backhaulStateId) {
    switch (backhaulStateId) {
        case BackhaulStateId::ROOT: return alleycat_rdn_RdnStatus_Role_ROLE_ROOT;
        case BackhaulStateId::SEEK: return alleycat_rdn_RdnStatus_Role_ROLE_SEEKING;
        case BackhaulStateId::JOIN: return alleycat_rdn_RdnStatus_Role_ROLE_JOINING;
        case BackhaulStateId::CHILD: return alleycat_rdn_RdnStatus_Role_ROLE_CHILD;
        // The app has not been mounted yet, or is still listening after boot.
        default: return alleycat_rdn_RdnStatus_Role_ROLE_BOOT;
    }
}

}  // namespace

alleycat_rdn_RdnStatus fillRdnStatus(const RdnStatusSource& source) {
    alleycat_rdn_RdnStatus status = alleycat_rdn_RdnStatus_init_zero;
    const BackhaulContext& backhaul = *source.backhaul;

    status.node_id = source.nodeId;
    if (backhaul.peerComms != nullptr) {
        const uint8_t* mac = backhaul.peerComms->getMacAddress();
        if (mac != nullptr) std::memcpy(status.mac, mac, sizeof(status.mac));
    }
    // The field holds a terminator, so a longer hash is cut, never overrun.
    source.firmware.copy(status.firmware, sizeof(status.firmware) - 1);
    status.uptime_s = source.uptimeS;
    status.boot_count = source.bootCount;

    status.role = roleOf(backhaul.stateId);
    status.wired = backhaul.isWired();
    status.has_route = backhaul.hasRoute();
    status.depth = backhaul.advert.depth;
    status.parent_id = backhaul.parentId;
    // The parent's signal as its beats arrive, not the Wi-Fi stack's own figure:
    // asking the stack can block the main loop.
    const MeshNeighbor* parent = backhaul.neighbors.find(backhaul.parentId);
    status.parent_rssi = parent != nullptr ? parent->rssi : 0;
    status.child_count = backhaul.mesh != nullptr ? backhaul.mesh->getChildCount() : 0;
    // The advert lists this node first and the root last; the report runs the
    // other way, from the root down.
    const size_t pathLength = std::min<size_t>(backhaul.advert.pathLength,
                                               sizeof(status.path) / sizeof(status.path[0]));
    status.path_count = static_cast<pb_size_t>(pathLength);
    for (size_t index = 0; index < pathLength; ++index) {
        status.path[index] = backhaul.advert.path[pathLength - 1 - index];
    }
    status.frozen = backhaul.frozen;
    status.pinned_parent = backhaul.pinnedParent;

    status.route_epoch = backhaul.routeEpoch;
    status.parent_losses = backhaul.parentLosses;
    status.has_loss_causes = true;
    status.loss_causes.link = backhaul.lossesBy[static_cast<size_t>(LossCause::LINK)];
    status.loss_causes.silence = backhaul.lossesBy[static_cast<size_t>(LossCause::SILENCE)];
    status.loss_causes.route = backhaul.lossesBy[static_cast<size_t>(LossCause::ROUTE)];
    status.loss_causes.loop = backhaul.lossesBy[static_cast<size_t>(LossCause::LOOP)];
    status.join_failures = backhaul.joinFailures;
    status.beats_sent = backhaul.beatsSent;
    status.beats_refused = backhaul.beatsRefused;
    status.broker_sessions = source.uplink->sessionsOpened;

    status.free_heap = source.freeHeap;
    status.parent_gap_ms = source.parentGapMs;
    status.loop_stall_ms = source.loopStallMs;

    status.registry_size = source.registrySize;
    if (source.records != nullptr) {
        status.has_records = true;
        status.records.forwarded = source.records->forwarded;
        status.records.dropped_unknown_sender = source.records->droppedUnknownSender;
        status.records.dropped_offline = source.records->droppedOffline;
    }

    status.config_version = source.configVersion;

    status.time_synced = source.timeSynced;
    status.time_sync_age_s = source.timeSynced ? source.timeSyncAgeS : 0;
    status.utc_ms = source.timeSynced ? source.utcMs : 0;
    return status;
}

std::string encodeRdnStatus(const alleycat_rdn_RdnStatus& status) {
    std::array<uint8_t, alleycat_rdn_RdnStatus_size> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    if (!pb_encode(&stream, alleycat_rdn_RdnStatus_fields, &status)) {
        LOG_E(TAG, "status report did not encode: %s", PB_GET_ERROR(&stream));
        return {};
    }
    return std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written);
}
