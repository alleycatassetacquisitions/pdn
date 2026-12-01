#pragma once

#include <algorithm>
#include <atomic>
#include <vector>
#include <deque>
#include <queue>
#include <unordered_map>
#include <limits>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_timer.h>
#include "device/drivers/logger.hpp"
#include "device/drivers/driver-interface.hpp"
#include "wireless/mac-functions.hpp"
#include "device/drivers/peer-comms-types.hpp"
#include "esp32-driver-constants.hpp"

// sendData allocates every outbound packet with MALLOC_CAP_SPIRAM, so a build
// without PSRAM support fails here rather than at every send. A board whose
// PSRAM fails at boot still boots (SPIRAM_IGNORE_NOTFOUND), and then every send
// fails its allocation.
#if !defined(CONFIG_SPIRAM)
#error "esp-now-driver allocates with MALLOC_CAP_SPIRAM; CONFIG_SPIRAM must be enabled"
#endif

#define DEBUG_PRINT_ESP_NOW 0

//Use this mac address in order to reach all nearby devices
constexpr uint8_t PEER_BROADCAST_ADDR[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Max application payload per frame. ESP-NOW v2.0 (IDF 5.x, all-S3 targets)
// carries up to 1470 bytes in a single frame, so every packet type fits in
// one send — no multi-frame clustering.
constexpr size_t MAX_PKT_DATA_SIZE = ESP_NOW_MAX_DATA_LEN_V2 - sizeof(DataPktHdr);

// The head-roster handoff is the largest reliable payload and grows with
// MAX_CHAIN_MEMBERS. A cap bump that overflows this budget must break the build
// here, not silently fail sendData at runtime.
static_assert(sizeof(HeadTransferPayload) <= MAX_PKT_DATA_SIZE,
              "HeadTransferPayload exceeds the reliable-payload budget; "
              "lower MAX_CHAIN_MEMBERS or split the transfer across frames");
static_assert(sizeof(FirmwareChunkHeader) + FIRMWARE_CHUNK_SIZE <= MAX_PKT_DATA_SIZE,
              "a firmware chunk must fit one ESP-NOW v2 frame");

//Singleton class that handles communication over ESP-NOW protocol.
class EspNowDriver : public PeerCommsDriverInterface
{
public:
    /** Creates the process-wide singleton; call once at driver registration. */
    static EspNowDriver* CreateEspNowManager(const std::string& name) {
        instance = new EspNowDriver(name);
        return instance;
    }

    /** The process-wide singleton, or nullptr before CreateEspNowManager. */
    static EspNowDriver* GetInstance() {
        return instance;
    }

    /** Supplies the main-loop dispatch policy, including driver retries. */
    void setSendGate(bool (*gate)(PktType)) { sendGate = gate; }

    /** Drops blocked queued sends without releasing a slot still owed a callback. */
    void discardBlockedSends() {
        if (inFlight.ptr != nullptr && !canSend(inFlight)) inFlightCancelled = true;
        xSemaphoreTake(sendMutex, portMAX_DELAY);
        sendQueue.erase(std::remove_if(sendQueue.begin(), sendQueue.end(),
                                       [this](const DataSendBuffer& frame) {
                                           if (canSend(frame)) return false;
                                           free(frame.ptr);
                                           return true;
                                       }),
                        sendQueue.end());
        xSemaphoreGive(sendMutex);
    }

    // === PEER COMMS INTERFACE === //

    /**
     * Main-loop tick: retries a pending channel pin, drains the deferred receive
     * queue into the per-type packet handlers, then resolves any finished send
     * and hands the radio the next frame.
     *
     * Claims at most one frame per call, so a backlog drains over as many
     * Device::loop() iterations. sendData pumps its own frame, so this is the
     * path for frames left queued behind a busy slot, not for every send.
     * DriverManager walks a std::map keyed by driver name, and "peer_comms"
     * sorts ahead of "serial_in"/"serial_out".
     */
    void exec() override {
        // Re-pin armed by enable(): retry (paced) until the readback sticks,
        // re-issuing the disconnect each attempt to kill whatever STA attempt
        // is blocking the pin. Stops if an excursion takes the radio.
        if (channelPinPending && peerCommsState == PeerCommsState::ENABLED) {
            unsigned long now = nowMs();
            if (now - lastChannelPinMs >= CHANNEL_PIN_RETRY_MS) {
                lastChannelPinMs = now;
                esp_wifi_disconnect();
                if (pinEspNowChannel()) {
                    channelPinPending = false;
                    LOG_W("ENC", "channel pin recovered: on %d", ESPNOW_CHANNEL);
                }
            }
        }

        std::queue<DeferredPacket> pending;
        xSemaphoreTake(recvMutex, portMAX_DELAY);
        std::swap(pending, recvQueue);
        recvQueueBytes = 0;
        const uint32_t dropped = droppedRecvPackets;
        droppedRecvPackets = 0;
        xSemaphoreGive(recvMutex);
        if (dropped > 0) {
            LOG_W("ENC", "Dropped %lu received packets: receive queue over %u bytes",
                  static_cast<unsigned long>(dropped), static_cast<unsigned>(RECV_QUEUE_MAX_BYTES));
        }

        while (!pending.empty()) {
            auto& pkt = pending.front();
            PacketCallback cb = pktHandlerCallbacks[(int)pkt.type].first;
            if (cb) {
                cb(pkt.srcMac, pkt.data.data(), pkt.data.size(),
                   pktHandlerCallbacks[(int)pkt.type].second);
            }
            pending.pop();
        }

        // Order matters; applySendResult says why.
        applySendResult();
        startNextSend();
    }

    /**
     * Brings the radio into ESP-NOW mode: the station stack up, the association
     * dropped, PS_NONE, channel pinned (with exec() retry when a STA scan
     * blocks the pin).
     */
    void enable() override {
        // The STA netif must exist before esp_wifi_start(): esp_netif_start() runs
        // only off WIFI_EVENT_STA_START, so a netif created after that event has
        // been posted never starts, never gets an MTU, and DHCP refuses it.
        // ESP-NOW needs no netif; the HTTP driver's WiFi excursion does. This
        // runs first on every boot, but enable() re-runs on each return to
        // ESP-NOW mode, so the steps are guarded rather than assumed-once.
        wifi_mode_t currentMode;
        if (esp_wifi_get_mode(&currentMode) == ESP_ERR_WIFI_NOT_INIT) {
            // Both are checked because esp_netif_create_default_wifi_sta below
            // aborts through ESP_ERROR_CHECK rather than returning, so a failure
            // here would panic on the boot path instead of leaving a dead radio.
            // Already-created is the normal case when something else got here
            // first, and is not an error.
            const esp_err_t netifErr = esp_netif_init();
            const esp_err_t loopErr = esp_event_loop_create_default();
            if (netifErr != ESP_OK && netifErr != ESP_ERR_INVALID_STATE) {
                LOG_E("ENC", "esp_netif_init failed: %s", esp_err_to_name(netifErr));
                return;
            }
            if (loopErr != ESP_OK && loopErr != ESP_ERR_INVALID_STATE) {
                LOG_E("ENC", "esp_event_loop_create_default failed: %s", esp_err_to_name(loopErr));
                return;
            }
            wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
            // Station settings are RAM-only, even when record NVS cannot initialize.
            config.nvs_enable = 0;
            esp_err_t initErr = esp_wifi_init(&config);
            if (initErr != ESP_OK) {
                LOG_E("ENC", "esp_wifi_init failed: %s", esp_err_to_name(initErr));
                return;
            }
            // RAM rather than flash, so radio config is not rewritten to NVS on
            // every change.
            esp_wifi_set_storage(WIFI_STORAGE_RAM);
        }
        esp_wifi_set_mode(WIFI_MODE_STA);
        // Same ifkey guard the HTTP driver uses, so whichever arrives first
        // creates it once. Creating it also installs IDF's default STA event
        // handlers, which is what makes esp_netif_start() fire below.
        if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == nullptr) {
            esp_netif_create_default_wifi_sta();
        }
        esp_wifi_start();

        // Drops the AP association without stopping the radio, which ESP-NOW needs
        // left running. Nothing re-dials behind us: IDF does not retry an
        // association on its own, and the HTTP driver clears its own reconnect
        // flag before handing the radio back.
        esp_wifi_disconnect();

        // STA modem sleep defaults ON; with no AP the radio mostly sleeps and
        // peers can't return L2 ACKs, killing the link. PS_NONE keeps it on.
        esp_wifi_set_ps(WIFI_PS_NONE);

        // Settle between the mode change and the channel pin: esp_wifi_set_channel
        // fails while a connect or scan is in flight.
        static constexpr uint32_t WIFI_SETTLE_MS = 100;
        vTaskDelay(pdMS_TO_TICKS(WIFI_SETTLE_MS));

        channelPinPending = !pinEspNowChannel();
        if (channelPinPending) {
            // A STA connect/scan can still be in flight here (the HTTP driver's
            // disconnect handler can re-dial once before it gives the radio
            // back), and set_channel fails until it resolves. Without the retry,
            // ESP-NOW runs on whatever channel the scan stopped at until the
            // next mode switch.
            LOG_E("ENC", "channel pin to %d failed; retrying from exec()",
                  ESPNOW_CHANNEL);
            lastChannelPinMs = nowMs();
        }

        if (initializeEspNow() != 0) {
            // Leaving the state DISABLED keeps sendData refusing and lets a
            // later enable() try again. Marking it ENABLED would accept frames
            // the radio can never report, and the slot has no deadline.
            LOG_E("ENC", "ESPNOW init failed; staying disabled");
            peerCommsState = PeerCommsState::DISABLED;
            return;
        }
        peerCommsState = PeerCommsState::ENABLED;
    }

    /**
     * Tears down ESP-NOW for a WiFi excursion, releasing both the queued frames
     * and the one the radio holds.
     */
    void disable() override {
        // An excursion owns the radio now; the next enable() re-evaluates.
        channelPinPending = false;
        // Whatever is still queued does not go out: it would arrive after the
        // excursion as stale traffic, and the reliable layer resends what matters
        // once the radio is back. Nothing is handed to the radio here either —
        // esp_now_send returns before the frame is on the air, so the deinit below
        // would race it, and claiming a frame without first consuming a recorded
        // verdict would throw that verdict away.
        clearSendQueue();

        esp_err_t err = esp_now_deinit();
        if (err != ESP_OK) LOG_E("ENC", "ESPNOW Error deinitializing: 0x%X\n", err);

        // Unconditional: deinit unregisters the send callback, so the completion
        // that would clear the slot is never coming, and an occupied slot blocks
        // every later startNextSend. Leaving the state ENABLED would stop enable()
        // re-running. A completion that does still arrive lands on an empty slot
        // and applySendResult drops it.
        discardInFlight();
        peerCommsState = PeerCommsState::DISABLED;
    }

    /** Current radio mode (ESP-NOW enabled vs disabled for WiFi). */
    PeerCommsState getPeerCommsState() override {
        return peerCommsState;
    }

    /** Transitions the radio between ESP-NOW enabled and disabled states. */
    void setPeerCommsState(PeerCommsState state) override {
        if (state == PeerCommsState::ENABLED && peerCommsState != PeerCommsState::ENABLED) {
            enable();
        } else if (state == PeerCommsState::DISABLED &&
                   peerCommsState != PeerCommsState::DISABLED) {
            disable();
        }
    }

    /**
     * Queues the frame and offers it to the radio; a frame behind a busy slot
     * waits for a later exec().
     */
    int sendData(const uint8_t* dst, PktType packetType, const uint8_t* data, const size_t length) override {
        // Refused rather than queued while the radio is down. A queued frame
        // would outlive the excursion and go out afterwards as stale traffic,
        // and an excursion long enough to matter would grow the queue by one
        // allocation per attempt. Callers that care retry; the reliable layer
        // has its own timer.
        if (peerCommsState != PeerCommsState::ENABLED) return -1;
        if (sendGate != nullptr && !sendGate(packetType)) return -1;
        if (length > MAX_PKT_DATA_SIZE) {
            LOG_W("ENC", "ESP-NOW: Tried to send too large of buffer: %u of max %u\n",
                  length,
                  MAX_PKT_DATA_SIZE);
            return -1;
        }

        // One frame carries the whole payload (ESP-NOW v2.0). Build header +
        // data in a single buffer and queue it.
        uint8_t* buf = static_cast<uint8_t*>(
            heap_caps_malloc(sizeof(DataPktHdr) + length, MALLOC_CAP_SPIRAM));
        if (!buf) {
            LOG_E("ENC", "Failed to allocate %lu byte buffer for ESP-NOW send\n",
                  sizeof(DataPktHdr) + length);
            return -1;
        }

        DataPktHdr* hdr = reinterpret_cast<DataPktHdr*>(buf);
        hdr->packetType = packetType;
        memcpy(buf + sizeof(DataPktHdr), data, length);

        DataSendBuffer buffer;
        memcpy(buffer.dstMac, dst, ESP_NOW_ETH_ALEN);
        buffer.ptr = buf;
        buffer.len = sizeof(DataPktHdr) + length;

        xSemaphoreTake(sendMutex, portMAX_DELAY);
        sendQueue.push_back(buffer);
        xSemaphoreGive(sendMutex);

        // Offered now rather than at the next exec(), so a send does not wait a
        // whole tick for the radio. Every caller is on the main loop, so the slot
        // keeps its single owner.
        startNextSend();
        return 0;
    }

    // Set the packet handler for a particular packet type
    // Only one handler can be registered per packet type at a time, so if a new
    // packet handler is registered for a packet type that has an existing handler,
    // the existing handler is automatically unregistered
    // userArg will be saved per packet type and will be passed in unmodified to
    // packet handler for that packet type (when a packet of that type is receieved)
    /**
     * One handler per packet type; registering replaces any existing one.
     * ctx is stored per type and passed back unmodified to the handler.
     */
    void setPacketHandler(PktType packetType, PacketCallback callback, void* ctx) override {
        pktHandlerCallbacks[(int)packetType].first = callback;
        pktHandlerCallbacks[(int)packetType].second = ctx;
    }

    // Unregister packet handler for specified packet type
    /** Removes the handler for a packet type. */
    void clearPacketHandler(PktType packetType) override {
        pktHandlerCallbacks[(int)packetType].first = nullptr;
    }

    /**
     * Radio send-result handler, one per PktType. Fired on the main loop, from
     * whichever call resolves the frame, when the send callback reports
     * SEND_SUCCESS or a final SEND_FAIL for a packet of this type. Drives the
     * reliable-transport ack.
     */
    void setSendStatusHandler(PktType packetType, SendStatusCallback callback, void* ctx) override {
        sendStatusHandlers[(int)packetType].first = callback;
        sendStatusHandlers[(int)packetType].second = ctx;
    }

    /** Removes the send-result handler for a packet type. */
    void clearSendStatusHandler(PktType packetType) override {
        sendStatusHandlers[(int)packetType].first = nullptr;
    }

    /** True when no frame is queued or awaiting its send report. */
    bool isSendQueueEmpty() override {
        xSemaphoreTake(sendMutex, portMAX_DELAY);
        const bool empty = sendQueue.empty();
        xSemaphoreGive(sendMutex);
        return empty && inFlight.ptr == nullptr;
    }

    // Called by DriverManager at startup - we don't initialize ESP-NOW here
    // because WiFi must be set up first. Actual init happens in connect().
    /** Driver-interface initialization hook; radio setup happens in connect(). */
    int initialize() override {
        // No-op: ESP-NOW initialization requires WiFi to be running first.
        // The actual initialization happens in connect() -> initializeEspNow()
        return 0;
    }

    /**
     * Last RSSI captured for a peer from its receive callbacks; RSSI_UNKNOWN if
     * none seen.
     */
    int getRssiForPeer(const uint8_t* macAddr) override {
        const uint64_t macAddr64 = MacToUInt64(macAddr);
        int rssi = RSSI_UNKNOWN;
        xSemaphoreTake(recvMutex, portMAX_DELAY);
        std::unordered_map<uint64_t, int>::const_iterator entry =
            rssiTracker.find(macAddr64);
        if (entry != rssiTracker.end()) rssi = entry->second;
        xSemaphoreGive(recvMutex);
        return rssi;
    }

private:
    static EspNowDriver* instance;

    // What the radio's send callback recorded about the frame in the slot. The
    // callback carries no handle for the frame it finished, so this is a verdict
    // rather than an identity: exec() pairs it with whatever the slot holds.
    enum class Completion : uint8_t { NONE, SUCCEEDED, FAILED };

    // Struct definitions must come before methods that use them
    struct DeferredPacket {
        PktType type;
        uint8_t srcMac[6];
        std::vector<uint8_t> data;
    };

    struct DataSendBuffer
    {
        uint8_t dstMac[6];
        uint8_t* ptr;
        size_t len;
    };

    bool canSend(const DataSendBuffer& frame) const {
        const DataPktHdr* header = reinterpret_cast<const DataPktHdr*>(frame.ptr);
        return sendGate == nullptr || sendGate(header->packetType);
    }

    bool (*sendGate)(PktType) = nullptr;
    bool inFlightCancelled = false;

    explicit EspNowDriver(const std::string& name)
        : PeerCommsDriverInterface(name)
        , recvMutex(xSemaphoreCreateMutex())
        , sendMutex(xSemaphoreCreateMutex())
        , pktHandlerCallbacks((int)PktType::kNumPacketTypes, std::pair<PacketCallback, void*>(nullptr, nullptr))
        , sendStatusHandlers((int)PktType::kNumPacketTypes, std::pair<SendStatusCallback, void*>(nullptr, nullptr)) {
        // ESP-NOW initialization happens in connect() -> initializeEspNow()
        // after WiFi has been set up. RSSI is read directly from each receive
        // callback (esp_now_recv_info_t::rx_ctrl), so no promiscuous mode.
    }

    // Actually initializes ESP-NOW - must be called after WiFi is configured
    int initializeEspNow() {
        // Initialize ESP-NOW
        esp_err_t err = esp_now_init();
        if(err != ESP_OK)
        {
            LOG_E("ENC", "ESPNOW failed to init: 0x%X\n", err);
            return -1;
        }
        
        // Register callbacks
        err = esp_now_register_recv_cb(EspNowDriver::EspNowRecvCallback);
        if(err != ESP_OK) {
            LOG_E("ENC", "ESPNOW Error registering recv cb: 0x%X\n", err);
            return -1;
        }
        
        err = esp_now_register_send_cb(EspNowDriver::EspNowSendCallback);
        if(err != ESP_OK) {
            LOG_E("ENC", "ESPNOW Error registering send cb: 0x%X\n", err);
            return -1;
        }

        // Register broadcast peer
        esp_now_peer_info_t broadcastPeer = {};
        memcpy(broadcastPeer.peer_addr, PEER_BROADCAST_ADDR, ESP_NOW_ETH_ALEN);
        err = esp_now_add_peer(&broadcastPeer);
        
        if(err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
            LOG_E("ENC", "ESPNOW Error registering broadcast peer: 0x%X\n", err);
            return err;
        }

        LOG_I("ENC", "ESPNOW initialization complete");

        return 0;
    }

    //ESP-NOW callbacks
    static void EspNowRecvCallback(const esp_now_recv_info_t *esp_now_info, const uint8_t *data, int data_len) {
        EspNowDriver* manager = EspNowDriver::GetInstance();

#if DEBUG_PRINT_ESP_NOW
        ESP_LOGD("ENC", "ESPNOW Recv Callback len %i from %X:%X:%X:%X:%X:%X\n", data_len,
            esp_now_info->src_addr[0], esp_now_info->src_addr[1], esp_now_info->src_addr[2],
            esp_now_info->src_addr[3], esp_now_info->src_addr[4], esp_now_info->src_addr[5]);
#endif

        if(data_len < sizeof(DataPktHdr)) {
            LOG_E("ENC", "Recieved buffer (%i bytes) was smaller than header (%u)\n", data_len, sizeof(DataPktHdr));
            return;
        }

        const auto* pktHdr = reinterpret_cast<const DataPktHdr*>(data);

#if DEBUG_PRINT_ESP_NOW
        ESP_LOGD("ENC", "Packet Type: %i\n", pktHdr->packetType);
#endif

        // Shares recvMutex: the main loop reads this through getRssiForPeer.
        if (esp_now_info->rx_ctrl != nullptr) {
            const uint64_t srcMac64 = MacToUInt64(esp_now_info->src_addr);
            xSemaphoreTake(manager->recvMutex, portMAX_DELAY);
            manager->rssiTracker[srcMac64] = esp_now_info->rx_ctrl->rssi;
            xSemaphoreGive(manager->recvMutex);
        }

        manager->HandlePktCallback(pktHdr->packetType, esp_now_info->src_addr,
                                   data + sizeof(DataPktHdr), data_len - sizeof(DataPktHdr));
    }

    static void EspNowSendCallback(const esp_now_send_info_t *esp_now_info, esp_now_send_status_t status) {
        EspNowDriver* manager = EspNowDriver::GetInstance();

#if DEBUG_PRINT_ESP_NOW
        ESP_LOGD("ENC", "ESPNOW Send Callback");
#endif

        // Records the verdict and returns; exec() acts on it against the slot on
        // the main loop. That split is what makes the slot single-writer: claim,
        // transmit, retry and release all happen on one task, so none can run
        // underneath another.
        //
        // tx_info->tx_status is the forward-compatible source; the `status`
        // parameter is documented for removal in a future IDF release. The two
        // enums share values (ESP_NOW_SEND_SUCCESS == WIFI_SEND_SUCCESS).
        manager->pendingCompletion.store(
            esp_now_info->tx_status == WIFI_SEND_SUCCESS ? Completion::SUCCEEDED
                                                        : Completion::FAILED,
            std::memory_order_release);
    }

    /**
     * Resolves a recorded completion against the slot: retry, or report and
     * release. Main loop only, from exec().
     *
     * A frame the radio accepts but never reports on holds the slot for good and
     * every later send queues behind it. Do not answer that with a timer: the
     * callback hands over no reference to the frame it finished, so a slot
     * released on a deadline charges the late verdict to whichever frame replaced
     * it, turning a stall into a wrong ack.
     */
    void applySendResult() {
        const Completion outcome =
            pendingCompletion.exchange(Completion::NONE, std::memory_order_acquire);
        if (outcome == Completion::NONE) return;
        // Nothing in the slot means the radio owed this for a frame disconnect()
        // already released. There is no frame to attribute it to, so drop it.
        // What keeps a stale verdict off a successor is discardInFlight clearing it
        // as it releases the slot, not call ordering: a stale verdict
        // is always consumed against an empty slot before the next frame is
        // claimed, so it can never be charged to a successor.
        if (inFlight.ptr == nullptr) return;
        if (inFlightCancelled || !canSend(inFlight)) {
            finishInFlight(false);
            return;
        }

        if (outcome == Completion::SUCCEEDED) {
            LOG_D("ENC", "Send SUCCESS");
            finishInFlight(true);
            return;
        }
        // Bounded by attempts, not wall clock. A retry is issued from exec(), so
        // each one already costs a loop period; a millisecond ceiling on top of
        // that would let the loop's own load decide how many attempts a frame
        // gets, and several senders have no retry but this one.
        if (inFlightRetries < MAX_SEND_RETRIES) {
            ++inFlightRetries;
            LOG_W("ENC", "Send FAILED (retry %d/%d)", inFlightRetries,
                  MAX_SEND_RETRIES);
            if (transmitInFlight()) return;
            // Refused, so no completion is coming for it either.
            finishInFlight(false);
            return;
        }
        LOG_E("ENC", "Send FAILED after %d attempts", inFlightRetries + 1);
        finishInFlight(false);
    }

    /**
     * Hands the radio the next waiting frame, if it is not already holding one.
     * Main loop only.
     *
     * The frame outlives the attempt for this driver's sake, not the radio's: the
     * radio copies it before esp_now_send returns (esp_now.h attention 4). A retry
     * re-sends the same bytes and the completion reads the payload back.
     */
    void startNextSend() {
        // exec() runs whatever the state, and esp_now_send must not follow a
        // deinit.
        if (peerCommsState != PeerCommsState::ENABLED) return;
        if (inFlight.ptr != nullptr) return;

        // The lock covers sendQueue and nothing else; the slot is this task's.
        DataSendBuffer next{};
        xSemaphoreTake(sendMutex, portMAX_DELAY);
        while (!sendQueue.empty() && !canSend(sendQueue.front())) {
            free(sendQueue.front().ptr);
            sendQueue.pop_front();
        }
        if (sendQueue.empty()) {
            xSemaphoreGive(sendMutex);
            return;
        }
        next = sendQueue.front();
        sendQueue.pop_front();
        xSemaphoreGive(sendMutex);

        inFlight = next;
        inFlightCancelled = false;
        inFlightRetries = 0;
        if (transmitInFlight()) return;

        // Refused, so no completion is coming for it. Recorded rather than
        // dispatched here: this runs from sendData as well as exec(), and reporting
        // a result inside a caller's own send would re-enter the reliable layer
        // while it is walking its groups. The next exec() consumes this, which also
        // gives ESP_ERR_ESPNOW_NO_MEM the pause esp_now.h asks for.
        pendingCompletion.store(Completion::FAILED, std::memory_order_release);
    }

    /**
     * Hands `inFlight` to the radio. True when the radio took it and a completion
     * is owed. Main loop only.
     */
    bool transmitInFlight() {
        if (memcmp(inFlight.dstMac, PEER_BROADCAST_ADDR, ESP_NOW_ETH_ALEN) != 0)
            EnsurePeerIsRegistered(inFlight.dstMac);

        const esp_err_t err = esp_now_send(inFlight.dstMac, inFlight.ptr, inFlight.len);
        if (err == ESP_OK) return true;
        LOG_E("ENC", "ESPNOW send refused: 0x%X", err);
        return false;
    }

    /**
     * Reports the slot's frame upward and releases it. Main loop only.
     *
     * Reports the failure verdict even though nothing consumes it today:
     * Both registrants drop `!success` on their first
     * line. An outcome class is the driver's to report, not to decide against.
     */
    void finishInFlight(bool success) {
        const DataSendBuffer frame = inFlight;
        inFlight = {};
        if (frame.ptr == nullptr) return;

        // Emptied before dispatch so a handler that tears the radio down cannot
        // double-free this frame: discardInFlight would free the slot's pointer,
        // and the free below owns it.
        const DataPktHdr* hdr = reinterpret_cast<const DataPktHdr*>(frame.ptr);
        const int type = (int)hdr->packetType;
        if (type < (int)PktType::kNumPacketTypes) {
            SendStatusCallback cb = sendStatusHandlers[type].first;
            if (cb) {
                cb(frame.dstMac, frame.ptr + sizeof(DataPktHdr),
                   frame.len - sizeof(DataPktHdr), success,
                   sendStatusHandlers[type].second);
            }
        }
        free(frame.ptr);
    }

    void clearSendQueue() {
        xSemaphoreTake(sendMutex, portMAX_DELAY);
        while (!sendQueue.empty()) {
            free(sendQueue.front().ptr);
            sendQueue.pop_front();
        }
        xSemaphoreGive(sendMutex);
    }

    /**
     * Releases the slot without reporting, for a teardown where no completion
     * will clear it. Safe even with a send outstanding: the radio copies the
     * frame before esp_now_send returns (esp_now.h attention 4), so it holds no
     * pointer into this buffer.
     */
    void discardInFlight() {
        free(inFlight.ptr);
        inFlight = {};
        // Any verdict the radio recorded belongs to the frame just released.
        // Clearing it stops the next frame being charged with it.
        pendingCompletion.store(Completion::NONE, std::memory_order_relaxed);
    }

    int EnsurePeerIsRegistered(const uint8_t* mac_addr) {
        if (esp_now_is_peer_exist(mac_addr)) return 0;

        // Zero-initialised so a failed call reads as an empty table: that skips
        // the eviction below and falls through to the add, which reports its own
        // error. Returning early instead would skip the registration this was
        // called to do and turn the send into a guaranteed NOT_FOUND.
        esp_now_peer_num_t num_peers = {};
        const esp_err_t countErr = esp_now_get_peer_num(&num_peers);
        if (countErr != ESP_OK)
            LOG_W("ENC", "ESP-NOW peer count unavailable: 0x%X", countErr);
        if (num_peers.total_num >= ESP_NOW_MAX_TOTAL_PEER_NUM) {
            // Full: give up a slot so the send can go out. Which one barely
            // matters, because whoever still wants the evicted MAC re-registers
            // it on its next send through this same function. fetch_peer walks
            // the radio's own list and returns only unicast entries, so the
            // broadcast peer added at init is never a candidate — it has to
            // outlive every unicast, since the send path never re-registers it.
            esp_now_peer_info_t victim = {};
            if (esp_now_fetch_peer(true, &victim) != ESP_OK) {
                LOG_W("ENC", "ESP-NOW peer table full with no unicast peer to drop");
                return -1;
            }
            esp_now_del_peer(victim.peer_addr);
        }

        esp_now_peer_info_t new_peer = {};
        memcpy(new_peer.peer_addr, mac_addr, ESP_NOW_ETH_ALEN);
        new_peer.channel = 0;
        new_peer.ifidx = WIFI_IF_STA;
        new_peer.encrypt = false;

        esp_err_t err = esp_now_add_peer(&new_peer);
        if (err != ESP_OK) {
            LOG_E("ENC", "Failed to add peer: 0x%X", err);
            return -1;
        }

        LOG_I("ENC", "Added peer: %02X:%02X:%02X:%02X:%02X:%02X",
              mac_addr[0], mac_addr[1], mac_addr[2],
              mac_addr[3], mac_addr[4], mac_addr[5]);

        return 0;
    }

    SemaphoreHandle_t recvMutex;
    std::queue<DeferredPacket> recvQueue;
    // Queued buffers are under SPIRAM_MALLOC_ALWAYSINTERNAL, so internal RAM; a seed's
    // chunks during setup's splash hold, before the first exec(), would exhaust it.
    size_t recvQueueBytes = 0;
    uint32_t droppedRecvPackets = 0;
    static constexpr size_t RECV_QUEUE_MAX_BYTES = 16384;

    SemaphoreHandle_t sendMutex;

    //Storage for packet handler callbacks and their user args
    std::vector<std::pair<PacketCallback, void*>> pktHandlerCallbacks;
    // Send-result handlers, one per PktType, mirroring pktHandlerCallbacks.
    std::vector<std::pair<SendStatusCallback, void*>> sendStatusHandlers;

    void HandlePktCallback(const PktType packetType, const uint8_t* srcMacAddr, const uint8_t* pktData, const size_t pktLen) {
        if((int)packetType >= (int)PktType::kNumPacketTypes)
        {
            LOG_E("ENC", "Recv invalid packet type: %u\n", (int)packetType);
            return;
        }

        xSemaphoreTake(recvMutex, portMAX_DELAY);
        if (recvQueueBytes + pktLen > RECV_QUEUE_MAX_BYTES) {
            droppedRecvPackets++;
        } else {
            recvQueueBytes += pktLen;
            DeferredPacket pkt;
            pkt.type = packetType;
            memcpy(pkt.srcMac, srcMacAddr, 6);
            pkt.data.assign(pktData, pktData + pktLen);
            recvQueue.push(std::move(pkt));
        }
        xSemaphoreGive(recvMutex);
    }

    uint8_t* getMacAddress() override {
        esp_read_mac(macAddress, ESP_MAC_WIFI_STA);
        return macAddress;
    }

    const uint8_t* getGlobalBroadcastAddress() override {
        return PEER_BROADCAST_ADDR;
    }

    // True when the radio is verifiably on ESPNOW_CHANNEL. esp_wifi_set_channel
    // ESP_FAILs while a STA connect/scan is in flight, so trust the readback,
    // not the call's return code.
    bool pinEspNowChannel() {
        esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);
        uint8_t primary;
        wifi_second_chan_t secondary;
        esp_wifi_get_channel(&primary, &secondary);
        LOG_I("ENC", "WiFi channel set to: %d (requested: %d)", primary,
              ESPNOW_CHANNEL);
        return primary == ESPNOW_CHANNEL;
    }

    // esp_timer counts microseconds since boot in 64 bits; narrowing is what
    // makes this wrap where a 32-bit millisecond count does.
    static unsigned long nowMs() {
        return static_cast<unsigned long>(esp_timer_get_time() / 1000);
    }

    static constexpr unsigned long CHANNEL_PIN_RETRY_MS = 100;
    bool channelPinPending = false;
    unsigned long lastChannelPinMs = 0;

    PeerCommsState peerCommsState = PeerCommsState::DISABLED;

    //Storage for MAC address
    uint8_t macAddress[6];

    static constexpr uint8_t MAX_SEND_RETRIES = 5;
    // The frame the radio currently owns; a null ptr means it is idle. Held out of
    // sendQueue so the queue only ever contains unclaimed frames. Main loop only —
    // claim, transmit, retry and release — which is why it needs no lock, and the
    // rule extends to anything that touches it. Add a lock before calling those
    // off the main loop.
    DataSendBuffer inFlight{};
    uint8_t inFlightRetries = 0;

    // The send path's only lock-free cross-task state: what the radio said about
    // the frame it last finished. Nothing is paired with it — the callback gets a destination
    // and the frame's bytes but no reference to what was queued, so a verdict
    // rejected on a mismatch would strand the slot with no way to release it.
    std::atomic<Completion> pendingCompletion{Completion::NONE};

    // Frames nobody has claimed yet. sendData is the one entry point a caller off
    // the main loop could reach, so the queue takes a lock even though every
    // caller today is on it.
    std::deque<DataSendBuffer> sendQueue;

    // Storage for rssi, filled from each ESP-NOW receive callback (rx_ctrl).
    // Written on the WiFi task and read from the main loop, so it shares
    // recvMutex with the receive queue that the same callback feeds. Uncapped: an
    // entry costs ~40 bytes of internal DRAM — allocations this small do not reach
    // PSRAM — and a cap would have to evict a live
    // peer at the device count a real event reaches, leaving it reading
    // RSSI_UNKNOWN — which the proximity tiers treat as the weakest signal.
    std::unordered_map<uint64_t, int> rssiTracker;
};
