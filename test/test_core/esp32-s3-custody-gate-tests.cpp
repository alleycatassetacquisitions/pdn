#include <gtest/gtest.h>

#include "../../lib/esp32-drivers/include/device/drivers/esp32-s3/esp32-s3-custody-gates.hpp"

#include <vector>

namespace {

using Esp32S3Custody::FlashState;
using Esp32S3Custody::OWNER_MARKER;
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
            return true;
        },
        [this](const Entry** iterator) {
            if (entries.empty()) return emptyStatus;
            *iterator = entries.data();
            return Status::SUCCESS;
        },
        [this](const Entry* iterator, Entry* entry) {
            if (iterator == entries.data() + unreadableEntry) return Status::FAILURE;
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

class TailOwnership : public testing::Test {
protected:
    TailOwnership()
        : flash(TAIL_SIZE, 0xff) {}

    bool canMount() {
        return Esp32S3Custody::verifyTailOwner(
        [this](size_t offset, void* bytes, size_t count) {
            if (offset < OWNER_SECTOR_SIZE && offset + count > OWNER_SECTOR_SIZE) return false;
            if (failedRead >= offset && failedRead < offset + count) return false;
            if (programCount != 0 && offset == 0 && readbackFails) return false;
            std::memcpy(bytes, flash.data() + offset, count);
            return true;
        },
        [this](const void* bytes, size_t count) {
            ++programCount;
            if (!programSucceeds) return false;
            std::memcpy(flash.data(), bytes, tornProgram ? count - 1 : count);
            return true;
        });
    }

    std::vector<uint8_t> flash;
    unsigned programCount = 0;
    size_t failedRead = TAIL_SIZE;
    bool readbackFails = false;
    bool programSucceeds = true;
    bool tornProgram = false;
};

TEST_F(TailOwnership, claimsBlankTailOnceAndDoesNotRewriteOwnedTail) {
    ASSERT_TRUE(canMount());
    EXPECT_EQ(programCount, 1u);
    flash.back() = 0;
    EXPECT_TRUE(canMount());
    EXPECT_EQ(programCount, 1u);
    flash[OWNER_SECTOR_SIZE - 1] = 0;
    EXPECT_FALSE(canMount());
    EXPECT_EQ(programCount, 1u);
}

TEST_F(TailOwnership, leavesAnUnmarkedFormerPartitionOrUnreadableTailUntouched) {
    flash.back() = 0;
    EXPECT_FALSE(canMount());
    flash.back() = 0xff;
    failedRead = TAIL_SIZE - 1;
    EXPECT_FALSE(canMount());
    EXPECT_EQ(programCount, 0u);
}

TEST_F(TailOwnership, rejectsAnInterruptedMarkerWithoutAttemptingRepair) {
    tornProgram = true;
    EXPECT_FALSE(canMount());
    tornProgram = false;
    EXPECT_FALSE(canMount());
    EXPECT_EQ(programCount, 1u);
}

TEST_F(TailOwnership, requiresSuccessfulProgrammingAndReadableVerification) {
    programSucceeds = false;
    EXPECT_FALSE(canMount());
    programSucceeds = true;
    readbackFails = true;
    EXPECT_FALSE(canMount());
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
    const AppPartition running{"pdn-custody-v3"};
    const AppPartition oldAlternate{"pdn-custody-v2"};
    const AppPartition compatibleAlternate{"pdn-custody-v3"};

    EXPECT_FALSE(scanFallbacks(&running, nullptr, nullptr));
    const AppPartition* missingRunning[] = {&compatibleAlternate};
    EXPECT_FALSE(scanFallbacks(&running, missingRunning, missingRunning + 1));
    const AppPartition* incompatible[] = {&running, &oldAlternate};
    EXPECT_FALSE(scanFallbacks(&running, incompatible, incompatible + 2));
    const AppPartition* unreadable[] = {&running, nullptr};
    EXPECT_FALSE(scanFallbacks(&running, unreadable, unreadable + 2));
    const AppPartition* compatible[] = {&compatibleAlternate, &running};
    EXPECT_TRUE(scanFallbacks(&running, compatible, compatible + 2));
}

}  // namespace
