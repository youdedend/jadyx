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
    // RomReadCache: hybrid 16 KiB random + 128 KiB sequential read-ahead, LRU, EOF, large bypass.
    {
        constexpr size_t BackingSize = 512 * 1024 + 37; // 32 full 16 KiB blocks + 37-byte tail
        std::vector<u8> backing(BackingSize);
        for (size_t i = 0; i < BackingSize; ++i) {
            backing[i] = static_cast<u8>((i * 31 + 17) & 0xFF);
        }
        size_t raw_calls = 0;
        size_t last_raw_len = 0;
        auto raw_read = [&](u8* dst, size_t len, size_t off) -> size_t {
            ++raw_calls;
            last_raw_len = len;
            if (off >= backing.size()) return 0;
            const size_t n = std::min(len, backing.size() - off);
            std::memcpy(dst, backing.data() + off, n);
            return n;
        };

        // 16-block (256 KiB) cap, min_file_size = 0 so synthetic 512 KiB file uses cache.
        Jadyx::RomReadCache cache{16 * Jadyx::RomReadCache::BlockSize, 0};
        std::vector<u8> buf(4096);

        // Random miss at block 0 -> fetches only 16 KiB (no 128 KiB amplification!).
        Check(cache.Read(buf.data(), 1024, 100, BackingSize, raw_read) == 1024);
        Check(std::memcmp(buf.data(), backing.data() + 100, 1024) == 0);
        Check(raw_calls == 1 && last_raw_len == Jadyx::RomReadCache::BlockSize);
        Check(cache.Misses() == 1 && cache.Hits() == 0 && cache.SequentialBursts() == 0);

        // Second small read inside block 0 -> cache hit, 0 extra raw reads.
        Check(cache.Read(buf.data(), 2048, 5000, BackingSize, raw_read) == 2048);
        Check(std::memcmp(buf.data(), backing.data() + 5000, 2048) == 0);
        Check(raw_calls == 1 && cache.Hits() == 1);

        // Non-adjacent random read at block 10 -> fetches only 16 KiB.
        const size_t b10 = 10 * Jadyx::RomReadCache::BlockSize + 64;
        Check(cache.Read(buf.data(), 256, b10, BackingSize, raw_read) == 256);
        Check(std::memcmp(buf.data(), backing.data() + b10, 256) == 0);
        Check(raw_calls == 2 && last_raw_len == Jadyx::RomReadCache::BlockSize && cache.SequentialBursts() == 0);

        // Sequential miss at block 11 (adjacent to block 10) -> triggers 128 KiB (8 x 16 KiB) burst!
        const size_t b11 = 11 * Jadyx::RomReadCache::BlockSize + 12;
        Check(cache.Read(buf.data(), 512, b11, BackingSize, raw_read) == 512);
        Check(std::memcmp(buf.data(), backing.data() + b11, 512) == 0);
        Check(raw_calls == 3 && last_raw_len == 8 * Jadyx::RomReadCache::BlockSize && cache.SequentialBursts() == 1);

        // Blocks 12..18 must now be instant cache hits (0 new raw reads)!
        const size_t b15 = 15 * Jadyx::RomReadCache::BlockSize + 99;
        Check(cache.Read(buf.data(), 512, b15, BackingSize, raw_read) == 512);
        Check(std::memcmp(buf.data(), backing.data() + b15, 512) == 0);
        Check(raw_calls == 3);

        // EOF tail clamps cleanly.
        Check(cache.Read(buf.data(), 100, BackingSize - 20, BackingSize, raw_read) == 20);
        Check(std::memcmp(buf.data(), backing.data() + BackingSize - 20, 20) == 0);

        // Large read (> MaxCachedRead) bypasses cache directly.
        std::vector<u8> big(BackingSize);
        const size_t calls_before = raw_calls;
        Check(cache.Read(big.data(), big.size(), 0, BackingSize, raw_read) == BackingSize);
        Check(raw_calls == calls_before + 1);
        Check(std::memcmp(big.data(), backing.data(), BackingSize) == 0);
    }
    std::puts("PASS content readers: truncated PFS/HFS/CNMT, ranges, overflow, names, attributes, metadata offset, Hybrid RomReadCache");
}
