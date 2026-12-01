#include <gtest/gtest.h>

#include "../../lib/esp32-drivers/include/device/drivers/esp32-s3/esp32-s3-custody-gates.hpp"

#include <vector>

namespace {

using Esp32S3Custody::FlashState;
using Esp32S3Custody::OWNER_SECTOR_SIZE;
using Esp32S3Custody::SharedContents;
using Esp32S3Custody::TAIL_SIZE;

class SharedInventory : public testing::Test {
protected:
    enum class Status { SUCCESS, END, FAILURE };

    struct Entry {
        char namespace_name[16];
    };

    bool canMount() {
        return Esp32S3Custody::inventorySharedNvs<const Entry*, Entry>(
        initialized, flash, Status::SUCCESS, Status::END, "ndn_matches",
        [this]() { return contents; },
        [this]() {
            if (!seedSucceeds) return false;
            entries.push_back(Entry{"pdn_inventory"});
            contents = SharedContents::HAS_KEYS;
            return true;
        },
        [this](const Entry** iterator) {
            if (entries.empty()) return emptyStatus;
            *iterator = entries.data();
            return Status::SUCCESS;
        },
        [this](const Entry* iterator, Entry* entry) {
            if (static_cast<size_t>(iterator - entries.data()) == unreadableEntry)
                return Status::FAILURE;
            *entry = *iterator;
            return Status::SUCCESS;
        },
        [this](const Entry** iterator) {
            ++*iterator;
            if (*iterator != entries.data() + entries.size()) return Status::SUCCESS;
            *iterator = nullptr;
            return terminalStatus;
        },
        [](const Entry*) {}, [this]() { return legacyAbsent; });
    }

    bool initialized = true;
    FlashState flash = FlashState::PROGRAMMED;
    SharedContents contents = SharedContents::HAS_KEYS;
    std::vector<Entry> entries{{"local_matches"}, {"crash_log"}};
    bool legacyAbsent = true;
    bool seedSucceeds = true;
    Status emptyStatus = Status::END;
    Status terminalStatus = Status::END;
    size_t unreadableEntry = 2;
};

TEST_F(SharedInventory, refusesFailedInitializationRawReadOrStats) {
    initialized = false;
    EXPECT_FALSE(canMount());
    initialized = true;
    flash = FlashState::UNREADABLE;
    EXPECT_FALSE(canMount());
    flash = FlashState::PROGRAMMED;
    contents = SharedContents::UNAVAILABLE;
    EXPECT_FALSE(canMount());
}

TEST_F(SharedInventory, onlyFreshErasedSharedFlashMaySeedARequiredIterator) {
    entries.clear();
    contents = SharedContents::NO_KEYS;
    EXPECT_FALSE(canMount());
    EXPECT_TRUE(entries.empty());
    flash = FlashState::ERASED;
    seedSucceeds = false;
    EXPECT_FALSE(canMount());
    seedSucceeds = true;
    EXPECT_TRUE(canMount());
}

TEST_F(SharedInventory, refusesMissingFailedOrNullSuccessfulInitialIterator) {
    entries.clear();
    for (Status status : {Status::END, Status::FAILURE, Status::SUCCESS}) {
        emptyStatus = status;
        EXPECT_FALSE(canMount());
    }
}

TEST_F(SharedInventory, checksEveryEntryAndRequiresACompleteScan) {
    EXPECT_TRUE(canMount());
    entries.back() = Entry{"ndn_matches"};
    EXPECT_FALSE(canMount());
    entries.back() = Entry{"other"};
    unreadableEntry = 1;
    EXPECT_FALSE(canMount());
    unreadableEntry = 2;
    terminalStatus = Status::FAILURE;
    EXPECT_FALSE(canMount());
}

TEST_F(SharedInventory, refusesEvenAnEmptyHistoricalNamespace) {
    legacyAbsent = false;
    EXPECT_FALSE(canMount());
}

class SharedOwnershipBoot : public SharedInventory {
protected:
    static constexpr size_t SHARED_SIZE = 2 * OWNER_SECTOR_SIZE;

    SharedOwnershipBoot()
        : sharedFlash(SHARED_SIZE, 0xff)
        , tailFlash(TAIL_SIZE, 0xff) {
        entries.clear();
        contents = SharedContents::NO_KEYS;
    }

    bool boot() {
        flash = Esp32S3Custody::readFlashState(
        0, sharedFlash.size(), [this](size_t offset, void* bytes, size_t count) {
            if (failedSharedRead >= offset && failedSharedRead < offset + count) return false;
            std::memcpy(bytes, sharedFlash.data() + offset, count);
            return true;
        });
        bool programmedThisBoot = false;
        const bool owned = Esp32S3Custody::verifySharedNvsOwner(
        flash,
        [this, &programmedThisBoot](size_t offset, void* bytes, size_t count) {
            if (offset < OWNER_SECTOR_SIZE && offset + count > OWNER_SECTOR_SIZE) return false;
            if (failedTailRead >= offset && failedTailRead < offset + count) return false;
            if (programmedThisBoot && offset == 0 && readbackFails) return false;
            std::memcpy(bytes, tailFlash.data() + offset, count);
            return true;
        },
        [this, &programmedThisBoot](const void* bytes, size_t count) {
            ++programCount;
            if (!programSucceeds) return false;
            programmedThisBoot = true;
            std::memcpy(tailFlash.data(), bytes, tornProgram ? count - 1 : count);
            return true;
        });
        if (!owned) return false;
        // Model the writing SDK init before the logical view can be inventoried.
        ++sharedInitCount;
        sharedFlash[0] = 0;
        return canMount();
    }

    std::vector<uint8_t> sharedFlash;
    std::vector<uint8_t> tailFlash;
    unsigned sharedInitCount = 0;
    unsigned programCount = 0;
    size_t failedSharedRead = SHARED_SIZE;
    size_t failedTailRead = TAIL_SIZE;
    bool readbackFails = false;
    bool programSucceeds = true;
    bool tornProgram = false;
};

TEST_F(SharedOwnershipBoot, claimsBothBlankRegionsOnceAndAcceptsProgrammedSharedOnReboot) {
    ASSERT_TRUE(boot());
    EXPECT_EQ(sharedInitCount, 1u);
    EXPECT_EQ(programCount, 1u);
    tailFlash.back() = 0;
    EXPECT_TRUE(boot());
    EXPECT_EQ(sharedInitCount, 2u);
    EXPECT_EQ(programCount, 1u);
    tailFlash[OWNER_SECTOR_SIZE - 1] = 0;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 2u);
    EXPECT_EQ(programCount, 1u);
}

TEST_F(SharedOwnershipBoot, preservesCorruptLegacyPageEvenWhenLogicalInventoryWouldPass) {
    sharedFlash[0] = 0x7e;  // Corrupt page header hides the historical namespace and records.
    sharedFlash[OWNER_SECTOR_SIZE] = 0;  // Another page still has a visible, unrelated key.
    entries = {{"local_matches"}};
    contents = SharedContents::HAS_KEYS;
    ASSERT_TRUE(canMount());
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 0u);
    EXPECT_EQ(programCount, 0u);
    EXPECT_EQ(sharedFlash[0], 0x7e);
}

TEST_F(SharedOwnershipBoot, formerV3OwnerDoesNotEstablishSharedProvenance) {
    constexpr char formerMarker[] = "PDN-CUSTODY-TAIL-V3";
    std::memcpy(tailFlash.data(), formerMarker, sizeof(formerMarker));
    EXPECT_FALSE(boot());
    sharedFlash.back() = 0;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 0u);
    EXPECT_EQ(programCount, 0u);
}

TEST_F(SharedOwnershipBoot, leavesUnmarkedOccupiedTailOrUnreadableFlashUntouched) {
    tailFlash.back() = 0;
    EXPECT_FALSE(boot());
    tailFlash.back() = 0xff;
    failedTailRead = TAIL_SIZE - 1;
    EXPECT_FALSE(boot());
    failedTailRead = TAIL_SIZE;
    failedSharedRead = SHARED_SIZE - 1;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 0u);
    EXPECT_EQ(programCount, 0u);
}

TEST_F(SharedOwnershipBoot, refusesSharedReadErrorEvenWithAnExactMarker) {
    ASSERT_TRUE(boot());
    failedSharedRead = SHARED_SIZE - 1;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 1u);
    EXPECT_EQ(programCount, 1u);
}

TEST_F(SharedOwnershipBoot, rejectsATornMarkerWithoutAttemptingRepair) {
    tornProgram = true;
    EXPECT_FALSE(boot());
    tornProgram = false;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 0u);
    EXPECT_EQ(programCount, 1u);
}

TEST_F(SharedOwnershipBoot, retriesBlankFailedWriteAndRecognizesACompleteMarkerAfterReadFailure) {
    programSucceeds = false;
    EXPECT_FALSE(boot());
    programSucceeds = true;
    readbackFails = true;
    EXPECT_FALSE(boot());
    EXPECT_EQ(sharedInitCount, 0u);
    EXPECT_EQ(programCount, 2u);
    readbackFails = false;
    EXPECT_TRUE(boot());
    EXPECT_EQ(sharedInitCount, 1u);
    EXPECT_EQ(programCount, 2u);
}

TEST(Esp32S3Custody, sharedRawScanChecksForReadFailureBeyondProgrammedBytes) {
    const FlashState state =
    Esp32S3Custody::readFlashState(0, 1024, [](size_t offset, void* bytes, size_t count) {
        if (offset >= 512) return false;
        std::memset(bytes, 0, count);
        return true;
    });
    EXPECT_EQ(state, FlashState::UNREADABLE);
}

struct AppPartition {
    char project[32];
};

bool scanFallbacks(const AppPartition* running, const AppPartition* const* begin,
                   const AppPartition* const* end) {
    return Esp32S3Custody::inventoryFallbacks(
    begin, running, [](const AppPartition* const* iterator) { return *iterator; },
    [end](const AppPartition* const* iterator) { return ++iterator == end ? nullptr : iterator; },
    [](const AppPartition* const*) {},
    [](const AppPartition* partition) {
        return Esp32S3Custody::hasCustodyFormat(partition->project);
    });
}

TEST(Esp32S3Custody, fallbackScanRequiresRunningAppAndRejectsTheOldStorageFormat) {
    const AppPartition running{"pdn-custody-v3p"};
    const AppPartition oldAlternate{"pdn-custody-v2"};
    const AppPartition unsafeV3Alternate{"pdn-custody-v3"};
    const AppPartition compatibleAlternate{"pdn-custody-v3p"};

    EXPECT_FALSE(scanFallbacks(&running, nullptr, nullptr));
    const AppPartition* missingRunning[] = {&compatibleAlternate};
    EXPECT_FALSE(scanFallbacks(&running, missingRunning, missingRunning + 1));
    const AppPartition* incompatible[] = {&running, &oldAlternate};
    EXPECT_FALSE(scanFallbacks(&running, incompatible, incompatible + 2));
    const AppPartition* unsafeV3[] = {&running, &unsafeV3Alternate};
    EXPECT_FALSE(scanFallbacks(&running, unsafeV3, unsafeV3 + 2));
    const AppPartition* unreadable[] = {&running, nullptr};
    EXPECT_FALSE(scanFallbacks(&running, unreadable, unreadable + 2));
    const AppPartition* compatible[] = {&compatibleAlternate, &running};
    EXPECT_TRUE(scanFallbacks(&running, compatible, compatible + 2));
}

}  // namespace
