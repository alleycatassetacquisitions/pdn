#pragma once

#include <array>
#include <string>

#include "apps/player-fetch/band-registration.hpp"
#include "device/pdn.hpp"
#include "state/connect-state.hpp"
#include "state/state.hpp"
#include "utils/simple-timer.hpp"
#include "game/quickdraw-resources.hpp"
#include "game/player-provider.hpp"

class FirmwareUpdateManager;

namespace PlayerFetchStateId {
constexpr int PIN_ENTRY = 0;
constexpr int FETCH_USER = 1;
constexpr int CHOOSE_TEAM = 2;
constexpr int AWAIT_BAND = 3;
constexpr int WELCOME = 4;
constexpr int FETCH_PIN = 5;
constexpr int FIRMWARE_UPDATE = 31;
}  // namespace PlayerFetchStateId

constexpr unsigned long PLAYER_FETCH_FIRMWARE_HOLD_MS = 5000;
constexpr unsigned long PLAYER_FETCH_DEMO_HOLD_MS = 5000;
constexpr int FETCH_FAILURE_PAGE_TIMEOUT_MS = 3000;
constexpr int WELCOME_MESSAGE_TIMEOUT_MS = 5000;

class FetchPinState : public TypedState<PDN> {
public:
    /** Looks up an ordinary PIN over HTTPS without contacting the desk. */
    explicit FetchPinState(PlayerProvider* playerProvider);

    /** Stores the submitted PIN until the lookup state mounts. */
    void setPin(const char* pin);
    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;
    /** @return true when a decoded server profile has been applied. */
    bool transitionToWelcome() const;
    /** @return true once the failure page has been shown. */
    bool transitionToPinEntry() const;

private:
    PlayerProvider* playerProvider = nullptr;
    std::string pin;
    Player foundPlayer;
    SimpleTimer fetchTimer;
    SimpleTimer failurePageTimer;
    bool profileDecoded = false;
    bool transitionToWelcomeState = false;
    bool transitionToPinEntryState = false;
};

class PinEntryState : public TypedState<PDN> {
public:
    /** Default sign-in screen; sends ordinary PINs to @p fetchPin. */
    PinEntryState(PlayerProvider* playerProvider, FetchPinState* fetchPin);

    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;
    /** @return true when a non-demo PIN is submitted. */
    bool transitionToFetchPin() const;
    /** @return true when the player chooses the wristband desk. */
    bool transitionToAwaitBand() const;
    /** @return true when the player enters 0000 for Demo. */
    bool transitionToChooseTeam() const;
    /** @return true when the secondary-button firmware hold completed. */
    bool transitionToFirmwareUpdate() const;

private:
    void render(PDN* pdn) const;
    void submitDigit();

    PlayerProvider* playerProvider = nullptr;
    FetchPinState* fetchPin = nullptr;
    SimpleTimer mountedTimer;
    static constexpr size_t DIGIT_COUNT = 4;
    std::array<char, DIGIT_COUNT + 1> pin{};
    size_t digitIndex = 0;
    int digit = 0;
    bool displayIsDirty = false;
    bool transitionToFetchPinState = false;
    bool transitionToAwaitBandState = false;
    bool transitionToChooseTeamState = false;
    bool transitionToFirmwareUpdateState = false;
};

class AwaitBandState : public ConnectState<PDN> {
public:
    /**
     * The band waiting screen. Opens @p bandRegistration on mount and closes it on any exit
     * but the one to FetchUser; while it is up,
     * @p firmwareUpdateManager (may be null) takes updates.
     */
    AwaitBandState(RemoteDeviceCoordinator* remoteDeviceCoordinator, PlayerProvider* playerProvider,
                   BandRegistration* bandRegistration,
                   FirmwareUpdateManager* firmwareUpdateManager);
    /** @copydoc TypedState::~TypedState */
    ~AwaitBandState() override;

    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;
    /** @return true once the cabled FDN delivered the first piece of a registration. */
    bool transitionToFetchUser() const;
    /** @return true when the primary-button demo hold completed. */
    bool transitionToChooseTeam() const;
    /** @return true when the secondary-button firmware hold completed. */
    bool transitionToFirmwareUpdate() const;
    /** @return true when the player leaves desk registration for PIN entry. */
    bool transitionToPinEntry() const;

protected:
    bool isPrimaryRequired() override;
    bool isAuxRequired() override;

private:
    void onJackState(SerialIdentifier jack, const JackConnectionState& state);
    bool isHoldComplete(unsigned long heldMs, unsigned long holdMs);
    void renderWaitingScreen(PDN* pdn) const;

    PlayerProvider* playerProvider = nullptr;
    BandRegistration* bandRegistration = nullptr;
    FirmwareUpdateManager* firmwareUpdateManager = nullptr;
    SimpleTimer sinceMount;
    // Whether each jack's Connected FDN says the turn is open, from its jack events.
    std::array<bool, RemoteDeviceCoordinator::HELLO_JACKS.size()> turnIsOpenByJack{};
    bool displayIsDirty = false;
    bool transitionToFetchUserState = false;
    bool transitionToChooseTeamState = false;
    bool transitionToFirmwareUpdateState = false;
    bool transitionToPinEntryState = false;
};

/**
 * Waits, for up to REGISTRATION_ATTEMPT_MS from the first piece, for the rest of a band
 * registration an FDN started, and applies it through the two lookup events below.
 */
class FetchUserState : public TypedState<PDN> {
public:
    /** Loading screen while @p bandRegistration waits for the rest of its attempt. */
    FetchUserState(PlayerProvider* playerProvider, BandRegistration* bandRegistration);
    /** @copydoc TypedState::~TypedState */
    ~FetchUserState() override;

    /**
     * The FDN delivered @p found with its record key; applies its registration profile to the
     * provider's player, seeds the random generator from it and leads to Welcome. Ignored,
     * writing nothing, when no lookup is outstanding (timed out or already answered).
     */
    void onPlayerFound(const Player& found);
    /**
     * The FDN could not find the player. Shows the failure page, then returns to the waiting
     * screen. Ignored when no lookup is outstanding (timed out or already answered).
     */
    void onPlayerLookupFailed();
    /** @return true when the found player's profile is stored and welcome should mount. */
    bool transitionToWelcome() const;
    /** @return true when the lookup failed or timed out and the failure page finished. */
    bool transitionToAwaitBand() const;
    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;

private:
    void takeAnswer();
    void showLoadingGlyphs(PDN* pdn);
    void showAssetNotFoundPage(PDN* pdn);
    void beginFailurePage(PDN* pdn);

    PlayerProvider* playerProvider = nullptr;
    BandRegistration* bandRegistration = nullptr;
    SimpleTimer fetchTimer;
    SimpleTimer failurePageTimer;
    bool transitionToWelcomeState = false;
    bool transitionToAwaitBandState = false;
    bool showingFailurePage = false;
    bool failurePagePending = false;
    bool pieceTaken = false;
};

class ChooseTeamState : public TypedState<PDN> {
public:
    /** Role picker: MAC test UUID and "Test" if @p testIdentity, else nil UUID and "Demo". */
    ChooseTeamState(PlayerProvider* playerProvider, bool testIdentity);
    /** @copydoc TypedState::~TypedState */
    ~ChooseTeamState() override;

    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;
    /** @return true once a role is confirmed and the welcome screen should mount. */
    bool transitionToWelcome() const;

private:
    void renderUi(PDN* pdn) const;

    PlayerProvider* playerProvider = nullptr;
    const uint8_t* macAddress = nullptr;
    bool testIdentity = false;
    bool transitionToWelcomeState = false;
    bool displayIsDirty = false;
    bool hunterSelected = true;
};

class PlayerFetchWelcome : public TypedState<PDN> {
public:
    /** Short welcome screen with the player's name before the hub. */
    explicit PlayerFetchWelcome(PlayerProvider* playerProvider);
    /** @copydoc TypedState::~TypedState */
    ~PlayerFetchWelcome() override;

    /** @copydoc TypedState::onStateMounted */
    void onStateMounted(PDN* pdn) override;
    /** @copydoc TypedState::onStateLoop */
    void onStateLoop(PDN* pdn) override;
    /** @copydoc TypedState::onStateDismounted */
    void onStateDismounted(PDN* pdn) override;
    /** @return true when the welcome timer expires. */
    bool transitionToAwaken() const;

private:
    PlayerProvider* playerProvider = nullptr;
    SimpleTimer welcomeMessageTimer;
    bool transitionToAwakenState = false;
};
