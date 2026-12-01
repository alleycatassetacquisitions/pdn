#pragma once

#include <gtest/gtest.h>

#include "device/crash/crash-record-store.hpp"
#include "device/drivers/native/native-prefs-driver.hpp"

TEST(CrashRecordStoreTests, retainsLegacyAndNewCrashesWithoutAdvancingSentMark) {
    NativePrefsDriver storage("local-crashes", {CRASH_LOG_NAMESPACE});
    const std::string legacy = R"({"id":1,"ts":438,"rr":3,"commitHash":"a5a5a5a5"})";
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "rec_1", legacy), legacy.size());
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "seq", "1"), 1u);
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "sentSeq", "1"), 1u);
    CrashRecord record{};
    record.timestamp = 925;
    record.resetReason = 4;
    record.coreDumpDetails.emplace().exceptionCause = 0;
    record.coreDumpDetails->programCounter = 0x42001234;
    std::strcpy(record.coreDumpDetails->taskName, "main");
    std::strcpy(record.commitHash, "bbccdd00");
    ASSERT_TRUE(CrashRecordStore(storage).append(record));

    const CrashRecordStore afterBoot(storage);
    EXPECT_EQ(afterBoot.getCrashSequence(), 2u);
    EXPECT_EQ(afterBoot.getSentSequence(), 1u);
    EXPECT_EQ(storage.read(CRASH_LOG_NAMESPACE, "rec_1", ""), legacy);
    ASSERT_TRUE(afterBoot.readRecord(1, record));
    EXPECT_EQ(record.timestamp, 438u);
    EXPECT_EQ(record.resetReason, 3u);
    ASSERT_TRUE(afterBoot.readRecord(2, record));
    EXPECT_EQ(record.timestamp, 925u);
    EXPECT_EQ(record.resetReason, 4u);
    EXPECT_STREQ(record.commitHash, "bbccdd00");
    ASSERT_TRUE(record.coreDumpDetails.has_value());
    EXPECT_EQ(record.coreDumpDetails->exceptionCause, 0u);
    EXPECT_EQ(record.coreDumpDetails->programCounter, 0x42001234u);
    EXPECT_STREQ(record.coreDumpDetails->taskName, "main");
}

TEST(CrashRecordStoreTests, recoversCrashAfterSequenceWriteFails) {
    class CrashIndexFailureStorage : public NativePrefsDriver {
    public:
        /** Starts with an empty in-memory crash namespace. */
        CrashIndexFailureStorage()
            : NativePrefsDriver("crash-index", {CRASH_LOG_NAMESPACE}) {}
        /** Refuse only the compatibility index write to model interruption after payload. */
        size_t write(const std::string& area, const std::string& key,
                     const std::string& value) override {
            if (refuseIndex && key == "seq") return 0;
            return NativePrefsDriver::write(area, key, value);
        }
        bool refuseIndex = true;
    } storage;
    CrashRecord first{};
    first.timestamp = 1000;
    ASSERT_TRUE(CrashRecordStore(storage).append(first));

    CrashRecordStore afterBoot(storage);
    EXPECT_EQ(afterBoot.getCrashSequence(), 1u);
    CrashRecord second{};
    second.timestamp = 2000;
    EXPECT_FALSE(afterBoot.append(second));
    storage.refuseIndex = false;
    ASSERT_TRUE(afterBoot.append(second));
    ASSERT_TRUE(afterBoot.readRecord(1, first));
    EXPECT_EQ(first.timestamp, 1000u);
    ASSERT_TRUE(afterBoot.readRecord(2, second));
    EXPECT_EQ(second.timestamp, 2000u);
    EXPECT_EQ(afterBoot.getSentSequence(), 0u);
}

TEST(CrashRecordStoreTests, anUncertainNdnHeadDoesNotStopTheLocalRingFromRetainingNewCrashes) {
    NativePrefsDriver storage("crash-retention", {CRASH_LOG_NAMESPACE, "custody"});
    CrashRecordStore ring(storage, "custody");
    CrashRecord record{};
    for (uint32_t i = 1; i <= MAX_CRASH_ENTRIES; ++i) {
        record.timestamp = i * 100;
        ASSERT_TRUE(ring.append(record));
    }
    ASSERT_TRUE(storage.remove(CRASH_LOG_NAMESPACE, "rec_1"));
    uint32_t pending = 0;
    EXPECT_FALSE(ring.readPending(pending, record));
    EXPECT_FALSE(ring.markNdnSaved(2));

    record.timestamp = 1100;
    ASSERT_TRUE(ring.append(record));
    const CrashRecordStore afterBoot(storage, "custody");
    EXPECT_EQ(afterBoot.getCrashSequence(), MAX_CRASH_ENTRIES + 1);
    EXPECT_FALSE(afterBoot.readRecord(1, record));
    ASSERT_TRUE(afterBoot.readRecord(MAX_CRASH_ENTRIES + 1, record));
    EXPECT_EQ(record.timestamp, 1100u);
    ASSERT_TRUE(afterBoot.readPending(pending, record));
    EXPECT_EQ(pending, 2u);
    EXPECT_EQ(storage.read("custody", "ndnSaved", ""), "");
}
