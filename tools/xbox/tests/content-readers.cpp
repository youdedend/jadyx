// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Production readers with synthetic bytes; no keys, firmware or game data.
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include "common/logging.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/partition_filesystem.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"
#include "jadyx/storage/rom_read_cache.h"
void AssertFatalImpl(){std::abort();}
void AssertFailSoftImpl(){std::abort();}
void AssertFailedAt(const char*){std::abort();}
void UnreachableAt(const char*){std::abort();}
namespace Common::Log { void FmtLogMessageImpl(Class,Level,const char*,unsigned,const char*,fmt::string_view,const fmt::format_args&){} }
using namespace FileSys;
void Check(bool ok) { if (!ok) std::abort(); }
template <class T> void Put(std::vector<u8>& bytes, size_t offset, const T& object) {
    Check(offset + sizeof(T) <= bytes.size()); std::memcpy(bytes.data()+offset, &object, sizeof(T));
}
bool PfsOk(std::vector<u8> bytes) {
    PartitionFilesystem pfs{std::make_shared<VectorVfsFile>(std::move(bytes))};
    return pfs.GetStatus() == Loader::ResultStatus::Success;
}
std::vector<u8> Pfs(bool hfs = false) {
    const size_t table = hfs ? 64 : 24;
    std::vector<u8> bytes(16+table+2+4);
    Put(bytes, 0, hfs ? u32{0x30534648} : u32{0x30534650});
    Put(bytes, 4, u32{1}); Put(bytes, 8, u32{2});
    Put(bytes, 24, u64{4}); bytes[16+table]='a';
    return bytes;
}
int main() {
    for (bool hfs : {false,true}) {
        const auto valid=Pfs(hfs); Check(PfsOk(valid));
        for (size_t size=0;size<valid.size();++size) {
            auto bad=valid; bad.resize(size); Check(!PfsOk(bad));
        }
        auto bad=valid; Put(bad,4,u32{0xffffffff}); Check(!PfsOk(bad));
        bad=valid; Put(bad,8,u32{0xffffffff}); Check(!PfsOk(bad));
        bad=valid; Put(bad,16,u64{~u64{}}); Check(!PfsOk(bad));
        bad=valid; Put(bad,24,u64{~u64{}}); Check(!PfsOk(bad));
        bad=valid; Put(bad,32,u32{2}); Check(!PfsOk(bad));
        bad=valid; bad[16+(hfs?64:24)+1]='x'; Check(!PfsOk(bad));
        bad=valid; bad[16+(hfs?64:24)]='/'; Check(!PfsOk(bad));
    }
    // Trimmed XCI HFS0 tail clamping (allow_trimmed_tail = true) and hash_region_size > size.
    {
        auto trimmed = Pfs(true);
        trimmed.resize(trimmed.size() - 2); // 2 bytes short of declared size 4
        Check(!PfsOk(trimmed));             // strict default still rejects
        PartitionFilesystem pfs_trimmed{std::make_shared<VectorVfsFile>(trimmed), true};
        Check(pfs_trimmed.GetStatus() == Loader::ResultStatus::Success);
        Check(pfs_trimmed.GetFileSizes().at("a") == 2);

        auto hfs_hash = Pfs(true);
        Put(hfs_hash, 16 + 20, u32{0x200}); // hash_region_size (0x200) > entry size (4)
        Check(PfsOk(hfs_hash));
    }
    for (auto type : {TitleType::Update,TitleType::AOC}) {
        CNMTHeader header{}; header.title_id=0x0100123400000800ULL;
        header.title_version=65536; header.type=type; header.table_offset=24;
        header.number_content_entries=1; header.number_meta_entries=1;
        OptionalHeader ext{}; ext.title_id=0x0100123400000000ULL; ext.minimum_version=65536;
        ContentRecord content{}; content.type=ContentRecordType::Data;
        content.size[4]=1; content.size[5]=0x80;
        MetaRecord meta{}; meta.title_id=0x123456789ULL; meta.title_version=99;
        CNMT generated{header,ext,{content},{meta}};
        const auto bytes=generated.Serialize();
        CNMT parsed{std::make_shared<VectorVfsFile>(bytes)};
        Check(parsed.IsValid() && parsed.GetApplicationId()==u64{ext.title_id});
        Check(parsed.GetContentRecords()[0].GetSize()==(u64{1}<<32));
        Check(parsed.GetContentRecords()[0].GetAttributes()==0x80);
        Check(parsed.GetMetaRecords()[0].title_id==meta.title_id);
        Check(parsed.Serialize()==bytes);
        for(size_t size=0;size<bytes.size();++size) {
            auto bad=bytes; bad.resize(size);
            Check(!CNMT{std::make_shared<VectorVfsFile>(bad)}.IsValid());
        }
        auto bad=bytes; Put(bad,14,u16{65535});
        Check(!CNMT{std::make_shared<VectorVfsFile>(bad)}.IsValid());
        bad=bytes; bad[32+24+54]=0xff;
        Check(!CNMT{std::make_shared<VectorVfsFile>(bad)}.IsValid());
    }
    // RomReadCache: coalesced USB read-ahead, cross-block reads, LRU eviction, EOF, large bypass.
    {
        constexpr size_t BackingSize = 512 * 1024 + 37; // 4 full 128 KiB blocks + 37-byte tail
        std::vector<u8> backing(BackingSize);
        for (size_t i = 0; i < BackingSize; ++i) {
            backing[i] = static_cast<u8>((i * 31 + 17) & 0xFF);
        }
        size_t raw_calls = 0;
        auto raw_read = [&](u8* dst, size_t len, size_t off) -> size_t {
            ++raw_calls;
            if (off >= backing.size()) return 0;
            const size_t n = std::min(len, backing.size() - off);
            std::memcpy(dst, backing.data() + off, n);
            return n;
        };

        // 2-block (256 KiB) cap, min_file_size = 0 so synthetic 512 KiB file uses cache.
        Jadyx::RomReadCache cache{2 * Jadyx::RomReadCache::BlockSize, 0};
        std::vector<u8> buf(4096);

        // Two small reads in block 0 -> 1 raw read (miss + hit).
        Check(cache.Read(buf.data(), 1024, 100, BackingSize, raw_read) == 1024);
        Check(std::memcmp(buf.data(), backing.data() + 100, 1024) == 0);
        Check(raw_calls == 1 && cache.Misses() == 1 && cache.Hits() == 0);

        Check(cache.Read(buf.data(), 2048, 5000, BackingSize, raw_read) == 2048);
        Check(std::memcmp(buf.data(), backing.data() + 5000, 2048) == 0);
        Check(raw_calls == 1 && cache.Hits() == 1);

        // Cross-block read spanning block 0 -> block 1 -> 1 hit (block 0) + 1 miss (block 1).
        const size_t cross_off = Jadyx::RomReadCache::BlockSize - 512;
        Check(cache.Read(buf.data(), 1024, cross_off, BackingSize, raw_read) == 1024);
        Check(std::memcmp(buf.data(), backing.data() + cross_off, 1024) == 0);
        Check(raw_calls == 2 && cache.AllocatedBlocks() == 2);

        // Read block 2 -> evicts LRU block 0 (block 1 was touched more recently by cross-block).
        Check(cache.Read(buf.data(), 256, 2 * Jadyx::RomReadCache::BlockSize + 10, BackingSize, raw_read) == 256);
        Check(std::memcmp(buf.data(), backing.data() + 2 * Jadyx::RomReadCache::BlockSize + 10, 256) == 0);
        Check(raw_calls == 3 && cache.AllocatedBlocks() == 2);

        // Block 1 must still be resident (hit), while EOF tail in block 4 clamps cleanly.
        Check(cache.Read(buf.data(), 64, Jadyx::RomReadCache::BlockSize + 3, BackingSize, raw_read) == 64);
        Check(raw_calls == 3);
        Check(cache.Read(buf.data(), 100, BackingSize - 20, BackingSize, raw_read) == 20);
        Check(std::memcmp(buf.data(), backing.data() + BackingSize - 20, 20) == 0);

        // Large read (> MaxCachedRead) bypasses cache directly.
        std::vector<u8> big(BackingSize);
        const size_t calls_before = raw_calls;
        Check(cache.Read(big.data(), big.size(), 0, BackingSize, raw_read) == BackingSize);
        Check(raw_calls == calls_before + 1);
        Check(std::memcmp(big.data(), backing.data(), BackingSize) == 0);
    }
    std::puts("PASS content readers: truncated PFS/HFS/CNMT, ranges, overflow, names, attributes, metadata offset, RomReadCache");
}
