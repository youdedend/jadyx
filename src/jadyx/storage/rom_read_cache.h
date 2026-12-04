// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace Jadyx {

/// Process-wide per-handle USB/storage read-ahead block cache size in MiB (0 disables).
inline std::atomic<std::uint32_t> g_rom_read_cache_mib{8};

inline void SetRomReadCacheMiB(std::uint32_t mib) noexcept {
    g_rom_read_cache_mib.store(std::min<std::uint32_t>(mib, 32U), std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint32_t GetRomReadCacheMiB() noexcept {
    return g_rom_read_cache_mib.load(std::memory_order_relaxed);
}

/// Bounded LRU read-ahead block cache for large read-only game containers (XCI/NSP on USB).
/// Coalesces frequent small random RomFS reads into 128 KiB aligned blocks while letting large
/// sequential reads bypass the cache so streaming assets do not evict hot metadata/tables.
/// Caller must serialize access (e.g. StorageGameFile::mutex).
class RomReadCache {
public:
    static constexpr std::size_t BlockSize = 128 * 1024;
    static constexpr std::size_t MaxCachedRead = 512 * 1024;
    static constexpr std::size_t MinCachedFileSize = 64 * 1024 * 1024;

    RomReadCache() = default;
    explicit RomReadCache(std::size_t max_bytes,
                          std::size_t min_file_size = MinCachedFileSize) noexcept
        : configured_max_blocks(max_bytes / BlockSize),
          use_explicit_cap(true),
          min_file_bytes(min_file_size) {}

    template <typename RawReadFn>
    std::size_t Read(std::uint8_t* data, std::size_t length, std::size_t offset,
                     std::size_t file_size, RawReadFn&& raw_read) {
        if (!data || !length || offset >= file_size) {
            return 0;
        }
        length = std::min(length, file_size - offset);

        const std::size_t max_blocks = EffectiveMaxBlocks();
        if (max_blocks == 0 || file_size < min_file_bytes || length > MaxCachedRead) {
            return raw_read(data, length, offset);
        }

        std::size_t done = 0;
        while (done < length) {
            const std::size_t pos = offset + done;
            const std::uint64_t block_idx = static_cast<std::uint64_t>(pos / BlockSize);
            const std::size_t in_block = pos % BlockSize;
            const std::size_t want = std::min(length - done, BlockSize - in_block);

            Slot* slot = FindSlot(block_idx);
            if (!slot) {
                slot = FillSlot(block_idx, file_size, max_blocks, raw_read);
                if (!slot) {
                    break;
                }
            }
            if (in_block >= slot->valid_bytes) {
                break;
            }
            const std::size_t avail = std::min(want, slot->valid_bytes - in_block);
            std::memcpy(data + done, slot->bytes.data() + in_block, avail);
            done += avail;
            if (avail < want) {
                break;
            }
        }
        return done;
    }

    [[nodiscard]] std::uint64_t Hits() const noexcept { return hits; }
    [[nodiscard]] std::uint64_t Misses() const noexcept { return misses; }
    [[nodiscard]] std::size_t AllocatedBlocks() const noexcept { return slots.size(); }

private:
    struct Slot {
        std::uint64_t block_idx{};
        std::uint64_t stamp{};
        std::size_t valid_bytes{};
        std::vector<std::uint8_t> bytes;
    };

    [[nodiscard]] std::size_t EffectiveMaxBlocks() const noexcept {
        if (use_explicit_cap) {
            return configured_max_blocks;
        }
        const std::size_t mib = GetRomReadCacheMiB();
        return (mib * 1024 * 1024) / BlockSize;
    }

    Slot* FindSlot(std::uint64_t block_idx) noexcept {
        const auto it = index.find(block_idx);
        if (it == index.end()) {
            return nullptr;
        }
        Slot& slot = slots[it->second];
        slot.stamp = ++clock;
        ++hits;
        return &slot;
    }

    template <typename RawReadFn>
    Slot* FillSlot(std::uint64_t block_idx, std::size_t file_size, std::size_t max_blocks,
                   RawReadFn&& raw_read) {
        ++misses;
        const std::size_t block_offset = static_cast<std::size_t>(block_idx) * BlockSize;
        if (block_offset >= file_size) {
            return nullptr;
        }
        const std::size_t to_read = std::min(BlockSize, file_size - block_offset);

        std::size_t slot_idx = 0;
        if (slots.size() < max_blocks) {
            slot_idx = slots.size();
            Slot s{};
            s.bytes.resize(BlockSize);
            slots.push_back(std::move(s));
        } else {
            std::uint64_t oldest = slots[0].stamp;
            for (std::size_t i = 1; i < slots.size(); ++i) {
                if (slots[i].stamp < oldest) {
                    oldest = slots[i].stamp;
                    slot_idx = i;
                }
            }
            index.erase(slots[slot_idx].block_idx);
        }

        Slot& slot = slots[slot_idx];
        const std::size_t got = raw_read(slot.bytes.data(), to_read, block_offset);
        if (got == 0) {
            // Do not leave a zero-valid phantom entry in the index.
            slot.valid_bytes = 0;
            slot.stamp = 0;
            return nullptr;
        }
        slot.block_idx = block_idx;
        slot.valid_bytes = got;
        slot.stamp = ++clock;
        index.emplace(block_idx, slot_idx);
        return &slot;
    }

    std::size_t configured_max_blocks{};
    bool use_explicit_cap{};
    std::size_t min_file_bytes{MinCachedFileSize};
    std::uint64_t clock{};
    std::uint64_t hits{};
    std::uint64_t misses{};
    std::vector<Slot> slots;
    std::unordered_map<std::uint64_t, std::size_t> index;
};

} // namespace Jadyx
