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

/// Hybrid bounded LRU block cache for large read-only game containers (XCI/NSP on USB).
/// - Random misses fetch a compact 16 KiB aligned block (8x less amplification than 128 KiB on
///   scattered 4-8 KiB RomFS lookups).
/// - Sequential misses (block_idx == last_miss_block + 1) automatically coalesce into a single
///   128 KiB (8 x 16 KiB) read-ahead burst to accelerate contiguous asset streaming.
/// - Large reads (> 512 KiB) bypass the cache so big sequential streams do not evict hot tables.
/// Caller must serialize access (e.g. StorageGameFile::mutex).
class RomReadCache {
public:
    static constexpr std::size_t BlockSize = 16 * 1024;
    static constexpr std::size_t SequentialBurstBlocks = 8; // 8 x 16 KiB = 128 KiB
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
    [[nodiscard]] std::uint64_t SequentialBursts() const noexcept { return seq_bursts; }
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

    std::size_t AcquireSlot(std::size_t max_blocks) {
        if (slots.size() < max_blocks) {
            const std::size_t slot_idx = slots.size();
            Slot s{};
            s.bytes.resize(BlockSize);
            slots.push_back(std::move(s));
            return slot_idx;
        }
        std::size_t victim = 0;
        std::uint64_t oldest = slots[0].stamp;
        for (std::size_t i = 1; i < slots.size(); ++i) {
            if (slots[i].stamp < oldest) {
                oldest = slots[i].stamp;
                victim = i;
            }
        }
        if (slots[victim].valid_bytes != 0) {
            index.erase(slots[victim].block_idx);
            slots[victim].valid_bytes = 0;
        }
        return victim;
    }

    template <typename RawReadFn>
    Slot* FillSlot(std::uint64_t block_idx, std::size_t file_size, std::size_t max_blocks,
                   RawReadFn&& raw_read) {
        ++misses;
        const std::size_t block_offset = static_cast<std::size_t>(block_idx) * BlockSize;
        if (block_offset >= file_size) {
            return nullptr;
        }

        const bool is_sequential = has_last_miss && (block_idx == last_miss_block + 1);
        std::size_t burst_blocks = 1;
        if (is_sequential && max_blocks >= 2) {
            const std::size_t remaining_blocks =
                (file_size - block_offset + BlockSize - 1) / BlockSize;
            burst_blocks = std::min({SequentialBurstBlocks, remaining_blocks, max_blocks});
            // Stop burst before any block already resident in cache.
            for (std::size_t b = 1; b < burst_blocks; ++b) {
                if (index.contains(block_idx + b)) {
                    burst_blocks = b;
                    break;
                }
            }
        }

        if (burst_blocks == 1) {
            const std::size_t to_read = std::min(BlockSize, file_size - block_offset);
            const std::size_t slot_idx = AcquireSlot(max_blocks);
            Slot& slot = slots[slot_idx];
            const std::size_t got = raw_read(slot.bytes.data(), to_read, block_offset);
            if (got == 0) {
                slot.valid_bytes = 0;
                slot.stamp = 0;
                return nullptr;
            }
            slot.block_idx = block_idx;
            slot.valid_bytes = got;
            slot.stamp = ++clock;
            index.emplace(block_idx, slot_idx);
            has_last_miss = true;
            last_miss_block = block_idx;
            return &slot;
        }

        // Sequential burst: single coalesced USB read up to 128 KiB.
        ++seq_bursts;
        const std::size_t total_to_read =
            std::min(burst_blocks * BlockSize, file_size - block_offset);
        if (burst_scratch.size() < total_to_read) {
            burst_scratch.resize(SequentialBurstBlocks * BlockSize);
        }
        const std::size_t got = raw_read(burst_scratch.data(), total_to_read, block_offset);
        if (got == 0) {
            return nullptr;
        }

        std::size_t first_slot_idx = 0;
        std::size_t copied = 0;
        std::uint64_t last_populated = block_idx;
        for (std::size_t b = 0; b < burst_blocks && copied < got; ++b) {
            const std::size_t chunk = std::min(BlockSize, got - copied);
            const std::size_t slot_idx = AcquireSlot(max_blocks);
            if (b == 0) first_slot_idx = slot_idx;
            Slot& slot = slots[slot_idx];
            std::memcpy(slot.bytes.data(), burst_scratch.data() + copied, chunk);
            slot.block_idx = block_idx + b;
            slot.valid_bytes = chunk;
            slot.stamp = ++clock;
            index.emplace(block_idx + b, slot_idx);
            last_populated = block_idx + b;
            copied += chunk;
        }
        has_last_miss = true;
        last_miss_block = last_populated;
        return &slots[first_slot_idx];
    }

    std::size_t configured_max_blocks{};
    bool use_explicit_cap{};
    std::size_t min_file_bytes{MinCachedFileSize};
    std::uint64_t clock{};
    std::uint64_t hits{};
    std::uint64_t misses{};
    std::uint64_t seq_bursts{};
    bool has_last_miss{};
    std::uint64_t last_miss_block{};
    std::vector<Slot> slots;
    std::vector<std::uint8_t> burst_scratch;
    std::unordered_map<std::uint64_t, std::size_t> index;
};

} // namespace Jadyx
