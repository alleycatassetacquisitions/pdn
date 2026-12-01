#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace Esp32S3Custody {

inline constexpr uint32_t TAIL_OFFSET = 0x7e1000;
inline constexpr uint32_t OWNER_SECTOR_SIZE = 0x1000;
inline constexpr uint32_t TAIL_SIZE = 0x1f000;
inline constexpr char PROJECT_NAME[] = "pdn-custody-v3p";
alignas(uint32_t) inline constexpr char OWNER_MARKER[] = "PDN-NVS-TAIL-V3-NEW";

static_assert(TAIL_OFFSET <= UINT32_MAX - TAIL_SIZE);
static_assert(TAIL_OFFSET % OWNER_SECTOR_SIZE == 0 && TAIL_SIZE % OWNER_SECTOR_SIZE == 0);
static_assert(TAIL_SIZE > OWNER_SECTOR_SIZE && sizeof(OWNER_MARKER) % alignof(uint32_t) == 0);

/** Describes raw flash, independently of what NVS reports as present. */
enum class FlashState { UNREADABLE, ERASED, PROGRAMMED };

/** Describes the initialized shared store; namespace declarations are not keys. */
enum class SharedContents { UNAVAILABLE, NO_KEYS, HAS_KEYS };

/** Tests a buffer for the hardware's erased bit pattern. */
inline bool isErased(const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    return std::all_of(bytes, bytes + size, [](uint8_t value) { return value == 0xff; });
}

/** Scans the whole requested region, including read errors after programmed bytes. */
template <typename Read> FlashState readFlashState(size_t start, size_t end, Read read) {
    alignas(uint32_t) uint8_t buffer[256];
    FlashState state = FlashState::ERASED;
    for (size_t offset = start; offset < end;) {
        const size_t count = std::min(sizeof(buffer), end - offset);
        if (!read(offset, buffer, count)) return FlashState::UNREADABLE;
        if (!isErased(buffer, count)) state = FlashState::PROGRAMMED;
        offset += count;
    }
    return state;
}

/** Requires raw ownership before the SDK can change shared NVS or the custody tail. */
template <typename Read, typename Program>
bool verifySharedNvsOwner(FlashState shared, Read read, Program program) {
    if (shared == FlashState::UNREADABLE) return false;
    alignas(uint32_t) uint8_t marker[sizeof(OWNER_MARKER)];
    if (!read(0, marker, sizeof(marker))) return false;
    if (std::memcmp(marker, OWNER_MARKER, sizeof(marker)) != 0) {
        // Existing v3 tail markers did not attest to the original shared flash.
        if (shared != FlashState::ERASED || !isErased(marker, sizeof(marker)) ||
            readFlashState(sizeof(marker), OWNER_SECTOR_SIZE, read) != FlashState::ERASED ||
            readFlashState(OWNER_SECTOR_SIZE, TAIL_SIZE, read) != FlashState::ERASED ||
            !program(OWNER_MARKER, sizeof(OWNER_MARKER)) || !read(0, marker, sizeof(marker)) ||
            std::memcmp(marker, OWNER_MARKER, sizeof(marker)) != 0) {
            return false;
        }
    }
    return readFlashState(sizeof(marker), OWNER_SECTOR_SIZE, read) == FlashState::ERASED;
}

/** Requires a positive global inventory. Only a proven fresh shared store can seed one. */
template <typename Iterator, typename Entry, typename Status, typename Contents, typename Seed,
          typename Find, typename Inspect, typename Next, typename Release, typename CheckLegacy>
bool inventorySharedNvs(bool initialized, FlashState flash, Status success, Status end,
                        std::string_view legacyNamespace, Contents readContents, Seed seed,
                        Find find, Inspect inspect, Next next, Release release,
                        CheckLegacy hasNoLegacyNamespace) {
    if (!initialized || flash == FlashState::UNREADABLE) return false;
    const SharedContents contents = readContents();
    if (contents == SharedContents::UNAVAILABLE ||
        (contents == SharedContents::NO_KEYS && (flash != FlashState::ERASED || !seed()))) {
        return false;
    }

    Iterator iterator = nullptr;
    Status status = find(&iterator);
    if (status != success || iterator == nullptr) {
        release(iterator);
        return false;
    }
    do {
        Entry entry{};
        if (inspect(iterator, &entry) != success || entry.namespace_name[0] == '\0' ||
            std::memchr(entry.namespace_name, '\0', sizeof(entry.namespace_name)) == nullptr ||
            legacyNamespace == entry.namespace_name) {
            release(iterator);
            return false;
        }
        status = next(&iterator);
    } while (status == success && iterator != nullptr);

    const bool completed = status == end && iterator == nullptr;
    release(iterator);
    return completed && hasNoLegacyNamespace();
}

/** Matches the complete project name, not a prefix shared by old or other formats. */
inline bool hasCustodyFormat(const char* projectName) {
    return std::memcmp(projectName, PROJECT_NAME, sizeof(PROJECT_NAME)) == 0;
}

/** Requires an allocated iterator, the known running app, and compatible alternate slots. */
template <typename Iterator, typename Partition, typename Get, typename Next, typename Release,
          typename Compatible>
bool inventoryFallbacks(Iterator iterator, const Partition* running, Get get, Next next,
                        Release release, Compatible compatible) {
    if (iterator == nullptr) return false;
    bool sawRunning = false;
    while (iterator != nullptr) {
        const Partition* partition = get(iterator);
        if (partition == nullptr || (partition != running && !compatible(partition))) {
            release(iterator);
            return false;
        }
        if (partition == running) sawRunning = true;
        iterator = next(iterator);
    }
    return sawRunning;
}

}  // namespace Esp32S3Custody
