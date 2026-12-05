#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include "alleycat-server/desk-transaction.hpp"
#include <utility>
#include "alleycat-server/player-api.hpp"
#include "alleycat-server/player-provision-codec.hpp"
#include "device/application-frame-kind.hpp"
#include "device/drivers/band-reader.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/peer-comms-types.hpp"
#include "device/remote-device-coordinator.hpp"
#include "device/wireless-manager.hpp"
#include "game/player-types.hpp"
#include "utils/secure-wipe.hpp"
#include "utils/simple-timer.hpp"

/** What the FDN registration screen shows. */
enum class RegistrationScreen : uint8_t {
    // Nobody can take a turn, no lookup, no result held: the screen is not needed.
    NONE,
    // The turn is the PDN's on `jack`; it is open while this screen shows.
    TAP_BAND,
    // The PDN on `jack` is next, but the band reader does not answer.
    NO_READER,
    // A tap's lookup for the PDN on `jack` runs.
    LOOKING_UP,
    // Key and profile went to the PDN on `jack`; its confirmation is awaited.
    CONFIRMING,
    // How the last lookup for `jack` ended.
    RESULT,
};

/** How a registration attempt ended. */
enum class RegistrationOutcome : uint8_t {
    // The PDN's context confirmed that the profile it was sent is applied.
    REGISTERED,
    // The PDN left before the profile was sent.
    PDN_LEFT,
    // The PDN left after the profile was sent, so it may have applied it.
    PDN_LEFT_UNCONFIRMED,
    // Key and profile went out, but the PDN did not confirm in time.
    NOT_CONFIRMED,
    KEY_NOT_ISSUED,
    NO_PLAYER,
    SERVER_NOT_TRUSTED,
    LOOKUP_FAILED,
};

/** The registration screen's facts; `outcome` and `playerName` only for RESULT. */
struct RegistrationView {
    RegistrationScreen screen = RegistrationScreen::NONE;
    SerialIdentifier jack = SerialIdentifier::INPUT_JACK;
    RegistrationOutcome outcome = RegistrationOutcome::LOOKUP_FAILED;
    char playerName[PlayerLimits::NAME_BUFFER_SIZE] = {};

    /** @return true when both would draw the same screen. */
    bool operator==(const RegistrationView& other) const {
        return screen == other.screen && jack == other.jack && outcome == other.outcome &&
               strcmp(playerName, other.playerName) == 0;
    }
};

/** The two text lines of the FDN registration screen. */
struct RegistrationScreenLines {
    const char* top;
    const char* bottom;
};

/**
 * The text for @p view. The jack labels are the FDN's: JACK 1 for the primary
 * input jack, JACK 2 for the secondary. A registered result shows the player's
 * name from @p view, so the lines live as long as @p view does.
 */
inline RegistrationScreenLines getRegistrationScreenLines(const RegistrationView& view) {
    const char* jackLabel =
    view.jack == SerialIdentifier::INPUT_JACK_SECONDARY ? "JACK 2" : "JACK 1";
    switch (view.screen) {
        case RegistrationScreen::NONE: return {"", ""};
        case RegistrationScreen::TAP_BAND: return {"TAP BAND", jackLabel};
        case RegistrationScreen::NO_READER: return {"NO READER", jackLabel};
        case RegistrationScreen::LOOKING_UP: return {"LOOKING", "UP"};
        case RegistrationScreen::CONFIRMING: return {"SENT", "WAITING"};
        case RegistrationScreen::RESULT: break;
    }
    switch (view.outcome) {
        case RegistrationOutcome::REGISTERED: return {"WELCOME", view.playerName};
        case RegistrationOutcome::PDN_LEFT: return {"PDN LEFT", jackLabel};
        case RegistrationOutcome::PDN_LEFT_UNCONFIRMED: return {"UNCONFIRMED", "CHECK PDN"};
        case RegistrationOutcome::NOT_CONFIRMED: return {"UNABLE TO", "CONFIRM"};
        case RegistrationOutcome::KEY_NOT_ISSUED: return {"UNABLE TO", "ISSUE KEY"};
        case RegistrationOutcome::NO_PLAYER: return {"SEE DESK", jackLabel};
        case RegistrationOutcome::SERVER_NOT_TRUSTED: return {"SERVER", "NOT TRUSTED"};
        case RegistrationOutcome::LOOKUP_FAILED: break;
    }
    return {"UNABLE TO", "LOCATE ASSET"};
}

/** FDN half of optional, physically cabled desk registration. */
class FdnProvisioningManager {
public:
    using OnViewChanged = std::function<void(const RegistrationView&)>;
    static constexpr unsigned long REGISTRATION_PENDING_MS = 30000;
    static constexpr unsigned long LOOKUP_RESULT_HOLD_MS = 3000;
    static constexpr unsigned long LOOKUP_TIMEOUT_MS = 15000;
    static constexpr unsigned long OFFER_TIMEOUT_MS = 1500;

    /** Claims the desk's cable message slot; a missing reader never opens a turn. */
    FdnProvisioningManager(WirelessManager* wirelessManager,
                           RemoteDeviceCoordinator* remoteDeviceCoordinator, BandReader* bandReader,
                           std::function<void(SerialIdentifier)> readCable = {})
        : wirelessManager(wirelessManager)
        , remoteDeviceCoordinator(remoteDeviceCoordinator)
        , bandReader(bandReader)
        , readCable(std::move(readCable)) {
        remoteDeviceCoordinator->setOnApplicationFrame(
        ApplicationFrameKind::DESK_TRANSACTION,
        [this](SerialIdentifier jack, const uint8_t* bytes, size_t length) {
            onMessage(jack, bytes, length);
        },
        [this](SerialIdentifier jack, ApplicationFrameOutcome outcome) {
            if (phase == Phase::FINAL_WRITE && jack == attempt.jack &&
                outcome == ApplicationFrameOutcome::WRITTEN) {
                phase = Phase::CONFIRM;
            }
        });
        remoteDeviceCoordinator->setRegistrationTurnProvider([this](const uint8_t* mac) {
            return turnIsCurrent() && displayedTurn == advertisedTurn &&
                   std::memcmp(mac, this->remoteDeviceCoordinator->getPeerMac(advertisedTurn->jack),
                               6) == 0;
        });
        if (bandReader != nullptr) {
            bandReader->setTapHandler([this](const BandUid& uid) { onBandTap(uid); });
        }
    }

    /** Drops callbacks before the desk and its reader go away. */
    ~FdnProvisioningManager() {
        remoteDeviceCoordinator->setOnApplicationFrame(ApplicationFrameKind::DESK_TRANSACTION,
                                                       nullptr);
        remoteDeviceCoordinator->setRegistrationTurnProvider(nullptr);
        if (bandReader != nullptr) bandReader->setTapHandler(nullptr);
        if (phase == Phase::HTTP) {
            phase = Phase::IDLE;
            wirelessManager->enablePeerCommsMode();
        }
        wipeDelivery();
        secureWipe(uid.bytes.data(), uid.bytes.size());
    }

    /** Runs after HELLO processing; link turnover wins over deferred HTTP or cable work. */
    void sync() {
        readerResponds = bandReader != nullptr && bandReader->isResponding();
        const bool peerLeft = isActive() && !isCurrent(attempt);
        const bool expired = isActive() && deadline.hasReachedDeadline();
        if (peerLeft || expired) remoteDeviceCoordinator->cancelDeskWrite(attempt.jack);
        if (phase == Phase::CONFIRM && confirmPending) {
            end(RegistrationOutcome::REGISTERED);
        } else if (peerLeft) {
            end(phase == Phase::CONFIRM ? RegistrationOutcome::PDN_LEFT_UNCONFIRMED
                                        : RegistrationOutcome::PDN_LEFT);
        } else if (expired) {
            end(phase == Phase::CONFIRM ? RegistrationOutcome::NOT_CONFIRMED
                                        : RegistrationOutcome::LOOKUP_FAILED);
        }
        reconcileQueue();
        if (phase == Phase::ACCEPTED) startLookup();
        if (phase == Phase::READY && send(Message::READY)) phase = Phase::DELIVERING;
        if (phase == Phase::DELIVERING && pullPending) sendNextChunk();
        if (phase == Phase::HOLD && deadline.expired()) phase = Phase::IDLE;
        if (phase == Phase::IDLE && queueLength > 1 && rotation.expired()) {
            std::swap(queue[0], queue[1]);
            rotation.setTimer(REGISTRATION_PENDING_MS);
        }
        publishView();
    }

    /** Gates taps on the actual registration screen, not only on a queued peer. */
    void setRegistrationScreenShown(bool shown) {
        registrationScreenIsShown = shown;
        if (!shown) displayedTurn.reset();
    }

    /** Called only after the registration state's render completes. */
    void markViewDisplayed(const RegistrationView& view) {
        if (registrationScreenIsShown && view == shownView && !(displayedTurn == advertisedTurn)) {
            displayedTurn = advertisedTurn;
            remoteDeviceCoordinator->resendContext();
        }
    }

    /** Replaces the one view handler and replays the current presentation. */
    void setOnViewChanged(OnViewChanged listener) {
        onViewChanged = std::move(listener);
        publishView(true);
    }

private:
    using Header = DeskTransaction::Header;
    using Message = DeskTransaction::Message;
    enum class Phase : uint8_t {
        IDLE,
        OFFER,
        ACCEPTED,
        HTTP,
        READY,
        DELIVERING,
        FINAL_WRITE,
        CONFIRM,
        HOLD
    };

    struct Peer {
        SerialIdentifier jack = SerialIdentifier::INPUT_JACK;
        uint32_t session = 0;
        uint32_t join = 0;

        /** Only the same opt-in on the same continuous jack is interchangeable. */
        bool operator==(const Peer& other) const {
            return jack == other.jack && session == other.session && join == other.join;
        }
    };
    static constexpr std::array<SerialIdentifier, 2> JACKS = {
    SerialIdentifier::INPUT_JACK, SerialIdentifier::INPUT_JACK_SECONDARY};

    bool isActive() const { return phase != Phase::IDLE && phase != Phase::HOLD; }

    bool isCurrent(const Peer& peer) const {
        return peer.join != 0 &&
               peer.session == remoteDeviceCoordinator->getJackSession(peer.jack) &&
               std::any_of(joins.begin(), joins.end(),
                           [&peer](const Peer& observed) { return observed == peer; });
    }

    void reconcileQueue() {
        size_t kept = 0;
        for (size_t i = 0; i < queueLength; ++i) {
            PlayerProfile profile{};
            if (isCurrent(queue[i]) &&
                remoteDeviceCoordinator->getPeerPlayerProfile(queue[i].jack, profile) &&
                profile.registered == 0) {
                queue[kept++] = queue[i];
            }
        }
        queueLength = kept;
        for (const Peer& peer : joins) {
            PlayerProfile profile{};
            if (!isCurrent(peer) ||
                !remoteDeviceCoordinator->getPeerPlayerProfile(peer.jack, profile) ||
                profile.registered != 0 ||
                std::find(queue.begin(), queue.begin() + queueLength, peer) !=
                queue.begin() + queueLength) {
                continue;
            }
            queue[queueLength++] = peer;
            if (queueLength > 1) rotation.setTimer(REGISTRATION_PENDING_MS);
        }
    }

    bool turnIsCurrent() const {
        return advertisedTurn && phase == Phase::IDLE && queueLength != 0 &&
               queue[0] == *advertisedTurn && isCurrent(*advertisedTurn);
    }

    void publishView(bool replay = false) {
        RegistrationView view;
        std::optional<Peer> shownTurn;
        if (phase == Phase::HOLD) {
            view = resultView;
        } else if (isActive()) {
            view.jack = attempt.jack;
            view.screen = phase == Phase::CONFIRM ? RegistrationScreen::CONFIRMING
                                                  : RegistrationScreen::LOOKING_UP;
        } else if (queueLength != 0) {
            view.jack = queue[0].jack;
            view.screen =
            readerResponds ? RegistrationScreen::TAP_BAND : RegistrationScreen::NO_READER;
            if (readerResponds) shownTurn = queue[0];
        }
        const bool turnChanged = !(shownTurn == advertisedTurn);
        if (turnChanged) displayedTurn.reset();
        // No tap may bind the new head until the view has been published.
        if ((replay || !(view == shownView) || turnChanged) && onViewChanged) {
            advertisedTurn.reset();
            onViewChanged(view);
            advertisedTurn = shownTurn;
        } else if (!onViewChanged) {
            advertisedTurn.reset();
        }
        shownView = view;
        if (turnChanged) remoteDeviceCoordinator->resendContext();
    }

    void onBandTap(const BandUid& tapped) {
        if (advertisedTurn) refreshCable(advertisedTurn->jack);
        if (!registrationScreenIsShown || !readerResponds || !bandReader->isResponding() ||
            !turnIsCurrent() || !(displayedTurn == advertisedTurn) || !tapped.hasLookupLength()) {
            LOG_W("FDN_PROVISION", "Band tap ignored: no valid displayed turn or UID");
            return;
        }
        PlayerProfile profile{};
        if (!remoteDeviceCoordinator->getPeerPlayerProfile(advertisedTurn->jack, profile) ||
            profile.registered != 0)
            return;
        attempt = *advertisedTurn;
        if (++transaction == 0) ++transaction;
        if (!send(Message::OFFER)) return;
        uid = tapped;
        phase = Phase::OFFER;
        deadline.setTimer(OFFER_TIMEOUT_MS);
    }

    bool send(Message message, uint16_t offset = 0, const uint8_t* bytes = nullptr,
              size_t length = 0) {
        return isCurrent(attempt) &&
               DeskTransaction::send(*remoteDeviceCoordinator, attempt.jack,
                                     {message, attempt.join, transaction, offset}, bytes, length,
                                     deadline.getDeadline());
    }

    void onMessage(SerialIdentifier jack, const uint8_t* bytes, size_t length) {
        Header header{};
        const std::array<SerialIdentifier, 2>::const_iterator found =
        std::find(JACKS.begin(), JACKS.end(), jack);
        if (found == JACKS.end() || length != sizeof(Header) ||
            !DeskTransaction::read(bytes, length, header) ||
            remoteDeviceCoordinator->getPeerDeviceType(jack) != DeviceType::PDN)
            return;
        Peer& peer = joins[static_cast<size_t>(found - JACKS.begin())];
        if (header.transaction == 0 && header.offset == 0) {
            if (header.message == Message::JOIN) {
                const Peer joining{jack, remoteDeviceCoordinator->getJackSession(jack),
                                   header.join};
                remoteDeviceCoordinator->cancelDeskWriteIf(
                jack, [&] { return isActive() && attempt == peer && !(peer == joining); });
                peer = joining;
            } else if (header.message == Message::LEAVE) {
                bool matches = false;
                remoteDeviceCoordinator->cancelDeskWriteIf(jack, [&] {
                    matches = peer.join == header.join;
                    return matches && isActive() && attempt == peer;
                });
                if (matches) peer = {};
            }
            return;
        }
        if (!isActive() || !(peer == attempt) || !isCurrent(attempt) ||
            header.join != attempt.join || header.transaction != transaction ||
            deadline.hasReachedDeadline())
            return;
        if (phase == Phase::OFFER && header.message == Message::ACCEPT && header.offset == 0) {
            phase = Phase::ACCEPTED;
        } else if (phase == Phase::DELIVERING && header.message == Message::PULL &&
                   header.offset == delivered) {
            pullPending = true;
        } else if (header.message == Message::CONFIRM && header.offset == delivery.size() &&
                   (phase == Phase::CONFIRM ||
                    (phase == Phase::FINAL_WRITE &&
                     remoteDeviceCoordinator->hasDeskWriteStarted(jack)))) {
            confirmPending = true;
        }
    }

    void sendNextChunk() {
        const size_t count = DeskTransaction::chunkLength(delivered);
        if (!send(Message::DATA, static_cast<uint16_t>(delivered), delivery.data() + delivered,
                  count))
            return;
        pullPending = false;
        delivered += count;
        if (delivered == delivery.size()) {
            phase = Phase::FINAL_WRITE;
            wipeDelivery();
        }
    }

    void refreshCable(SerialIdentifier jack) {
        if (readCable) readCable(jack);
    }

    void startLookup() {
        phase = Phase::HTTP;
        deadline.setTimer(LOOKUP_TIMEOUT_MS);
        const uint32_t token = transaction;
        PlayerApi::getDevicePlayerByBand(
        wirelessManager, uid,
        [this, token](ProvisionLookupResult result, const Player& player, const RecordKey& key) {
            refreshCable(attempt.jack);
            if (phase != Phase::HTTP || token != transaction) return;
            if (!isCurrent(attempt)) {
                end(RegistrationOutcome::PDN_LEFT);
            } else if (deadline.hasReachedDeadline()) {
                end(RegistrationOutcome::LOOKUP_FAILED);
            } else if (result == ProvisionLookupResult::KEY_ISSUED) {
                const PlayerProvisionPacket profile = PlayerProvisionCodec::encode(player);
                memcpy(delivery.data(), key.getBytes(), RECORD_KEY_SIZE);
                memcpy(delivery.data() + RECORD_KEY_SIZE, &profile, sizeof(profile));
                memcpy(playerName, profile.playerName, sizeof(playerName));
                delivered = 0;
                phase = Phase::READY;
                deadline.setTimer(DeskTransaction::DELIVERY_TIMEOUT_MS);
                wirelessManager->enablePeerCommsMode();
            } else if (result == ProvisionLookupResult::KEY_NOT_ISSUED) {
                end(RegistrationOutcome::KEY_NOT_ISSUED);
            } else if (result == ProvisionLookupResult::SERVER_NOT_TRUSTED) {
                end(RegistrationOutcome::SERVER_NOT_TRUSTED);
            } else if (result == ProvisionLookupResult::NO_PLAYER) {
                end(RegistrationOutcome::NO_PLAYER);
            } else {
                end(RegistrationOutcome::LOOKUP_FAILED);
            }
        },
        [this, token]() {
            refreshCable(attempt.jack);
            return phase == Phase::HTTP && token == transaction && isCurrent(attempt) &&
                   !deadline.hasReachedDeadline();
        });
        secureWipe(uid.bytes.data(), uid.bytes.size());
    }

    void end(RegistrationOutcome outcome) {
        const bool heldWifi = phase == Phase::HTTP;
        phase = Phase::HOLD;
        pullPending = false;
        confirmPending = false;
        remoteDeviceCoordinator->cancelDeskWrite(attempt.jack);
        if (outcome == RegistrationOutcome::REGISTERED) {
            for (Peer& peer : joins) {
                if (peer == attempt) peer = {};
            }
        }
        if (heldWifi) wirelessManager->enablePeerCommsMode();
        deadline.setTimer(LOOKUP_RESULT_HOLD_MS);
        resultView = {};
        resultView.screen = RegistrationScreen::RESULT;
        resultView.jack = attempt.jack;
        resultView.outcome = outcome;
        if (outcome == RegistrationOutcome::REGISTERED) {
            memcpy(resultView.playerName, playerName, sizeof(playerName));
        } else {
            send(Message::FAILED);
        }
        secureWipe(uid.bytes.data(), uid.bytes.size());
        wipeDelivery();
        if (queueLength != 0 && queue[0] == attempt && outcome != RegistrationOutcome::REGISTERED) {
            std::rotate(queue.begin(), queue.begin() + 1, queue.begin() + queueLength);
        }
    }

    void wipeDelivery() { secureWipe(delivery.data(), delivery.size()); }

    WirelessManager* wirelessManager = nullptr;
    RemoteDeviceCoordinator* remoteDeviceCoordinator = nullptr;
    BandReader* bandReader = nullptr;
    std::function<void(SerialIdentifier)> readCable;
    bool pullPending = false;
    bool confirmPending = false;
    std::array<Peer, JACKS.size()> joins{};
    std::array<Peer, JACKS.size()> queue{};
    size_t queueLength = 0;
    Peer attempt;
    uint32_t transaction = 0;
    Phase phase = Phase::IDLE;
    SimpleTimer deadline;
    SimpleTimer rotation;
    BandUid uid;
    std::array<uint8_t, DeskTransaction::DELIVERY_SIZE> delivery{};
    size_t delivered = 0;
    char playerName[PlayerLimits::NAME_BUFFER_SIZE] = {};
    bool registrationScreenIsShown = false;
    bool readerResponds = false;
    std::optional<Peer> advertisedTurn;
    std::optional<Peer> displayedTurn;
    RegistrationView shownView;
    RegistrationView resultView;
    OnViewChanged onViewChanged;
};
