// SPDX-License-Identifier: GPL-2.0-or-later
#include <catch_amalgamated.hpp>
#include "partition_io.hpp"

extern "C" {
#include <ext4.h>
#include <ext4_fs.h>
#include <ext4_mkfs.h>
}

#include <algorithm>
#include <vector>

namespace {

// A partition handle sees offset zero. Only the fake driver adds the 1 MiB
// disk prefix. Reject any raw request that Windows could not satisfy.
struct MockPartition final : PartitionIO {
    static constexpr size_t base = 1 << 20;
    PartitionGeometry g;
    std::vector<uint8_t> disk;
    bool query_ok = true, io_ok = true, short_io = false;
    unsigned calls = 0, writes = 0;
    int64_t last_offset = -1;
    uint32_t last_length = 0;

    MockPartition(uint32_t logical, uint32_t physical, bool ro = true,
                  size_t size = 8192)
        : PartitionIO(ro), g{static_cast<int64_t>(size), logical, physical},
          disk(base + size + 4096, 0xA5)
    {
        for (size_t i = 0; i < size; ++i)
            disk[base + i] = static_cast<uint8_t>(i * 13 + i / 512);
    }

    bool query(PartitionGeometry& result) override
    {
        result = g;
        return query_ok;
    }

    bool raw_io(bool write, int64_t offset, void* buf, uint32_t len,
                uint32_t& done) override
    {
        ++calls;
        writes += write;
        last_offset = offset;
        last_length = len;
        if (offset < 0 || !len || offset % g.logical || len % g.logical ||
            reinterpret_cast<uintptr_t>(buf) % g.physical ||
            offset > g.length || len > g.length - offset ||
            uint64_t(offset) + len > disk.size() - base - 4096 || !io_ok)
            return false;
        done = short_io ? len - 1 : len;
        auto* p = disk.data() + base + offset;
        if (write)
            std::memcpy(p, buf, done);
        else
            std::memcpy(buf, p, done);
        return true;
    }
};

} // namespace

TEST_CASE("partition reads obey logical transfer and physical memory alignment", "[partition]")
{
    uint32_t logical = 512, physical = 4096;
    SECTION("512n") { physical = 512; }
    SECTION("512e") {}
    SECTION("4Kn") { logical = 4096; }
    MockPartition m(logical, physical);
    auto* b = &m.device;
    REQUIRE(ext4_block_init(b) == EOK);
    CHECK(b->part_offset == 0);
    uint8_t bytes[1026]{};
    auto* data = bytes + 1; // deliberately unaligned
    REQUIRE(b->bdif->bread(b, data, 2, 2) == EOK);
    CHECK(m.last_offset == (logical == 4096 ? 0 : 1024));
    CHECK(m.last_length == (logical == 4096 ? 4096 : 1024));
    CHECK(std::memcmp(data, m.disk.data() + m.base + 1024, 1024) == 0);
    CHECK(bytes[0] == 0);
    CHECK(bytes[1025] == 0);
    for (uint64_t pos : {1024, 1080, 1535, 2047, 4095, 8190}) {
        REQUIRE(ext4_block_readbytes(b, pos, data, 2) == EOK);
        CHECK(std::memcmp(data, m.disk.data() + m.base + pos, 2) == 0);
    }
    REQUIRE(b->bdif->bread(b, data, 7, 2) == EOK);
    CHECK(std::memcmp(data, m.disk.data() + m.base + 3584, 1024) == 0);
    REQUIRE(b->bdif->bread(b, data, 15, 1) == EOK);
    CHECK(m.last_offset + m.last_length == 8192);
    auto calls = m.calls;
    CHECK(b->bdif->bread(b, data, 15, 2) != EOK);
    CHECK(b->bdif->bread(b, data, 16, 1) != EOK);
    CHECK(b->bdif->bread(b, data, UINT64_MAX, 1) != EOK);
    CHECK(b->bdif->bread(b, data, 0, 0) != EOK);
    CHECK(b->bdif->bwrite(b, data, 0, 1) == EROFS);
    CHECK(ext4_block_fini(b) == EOK);
    CHECK(b->bdif->bread(b, data, 0, 1) != EOK);
    CHECK(m.calls == calls);
}

TEST_CASE("unverified geometry or unsafe access prevents partition mount", "[partition]")
{
    MockPartition m(4096, 4096);
    SECTION("query failed") { m.query_ok = false; }
    SECTION("missing logical") { m.g.logical = 0; }
    SECTION("missing physical") { m.g.physical = 0; }
    SECTION("inconsistent") { m.g.physical = 512; }
    SECTION("unsupported") { m.g.logical = 768; }
    SECTION("partial sector") { --m.g.length; }
    SECTION("invalid length") { m.g.length = -4096; }
    SECTION("geometry changed after close") {
        REQUIRE(ext4_block_init(&m.device) == EOK);
        REQUIRE(ext4_block_fini(&m.device) == EOK);
        m.g.length /= 2;
    }
    CHECK(ext4_block_init(&m.device) == EIO);
    CHECK(m.calls == 0);
}

TEST_CASE("4Kn refuses RW even during the preliminary RO probe", "[partition]")
{
    MockPartition m(4096, 4096, false);
    REQUIRE(ext4_device_register(&m.device, "rw_pending") == EOK);
    CHECK(ext4_mount("rw_pending", "/probe/", true) == EROFS);
    CHECK(ext4_device_unregister("rw_pending") == EOK);
    uint8_t buf[4096]{};
    CHECK(m.device.bdif->bwrite(&m.device, buf, 0, 8) == EROFS);
    CHECK(m.calls == 0);
}

TEST_CASE("oversized transfers fail before allocation or raw I/O", "[partition]")
{
    MockPartition m(4096, 4096);
    m.g.length = INT64_MAX - 4095;
    auto* b = &m.device;
    REQUIRE(ext4_block_init(b) == EOK);
    uint8_t byte{};
    CHECK(b->bdif->bread(b, &byte, 1, UINT32_MAX / 512) == EIO);
    CHECK(b->bdif->bread(b, &byte, 0, UINT32_MAX) == EIO);
    CHECK(b->bdif->bread(b, &byte, UINT64_MAX / 512 + 1, 1) == EIO);
    CHECK(m.calls == 0);
    CHECK(ext4_block_fini(b) == EOK);
}

TEST_CASE("API failure and short reads leave the caller buffer untouched", "[partition]")
{
    MockPartition m(4096, 4096);
    SECTION("API failure") { m.io_ok = false; }
    SECTION("short read") { m.short_io = true; }
    auto* b = &m.device;
    REQUIRE(ext4_block_init(b) == EOK);
    uint8_t buf[1024]{};
    CHECK(b->bdif->bread(b, buf, 2, 2) == EIO);
    CHECK(std::all_of(buf, buf + sizeof(buf), [](uint8_t v) { return v == 0; }));
    CHECK(ext4_block_fini(b) == EOK);
    CHECK(ext4_block_init(b) == EIO);
    CHECK(m.calls == 1);
}

TEST_CASE("512e writes are exact and bounded and stop on failure", "[partition]")
{
    MockPartition m(512, 4096, false);
    auto* b = &m.device;
    REQUIRE(ext4_block_init(b) == EOK);
    uint8_t buf[1024]{};
    CHECK(b->bdif->bwrite(b, buf, 15, 2) == EIO);
    CHECK(b->bdif->bwrite(b, buf, UINT64_MAX, 1) == EIO);
    CHECK(m.calls == 0);
    auto expected = m.disk;
    std::memset(expected.data() + m.base + 7680, 0, 512);
    REQUIRE(b->bdif->bwrite(b, buf, 15, 1) == EOK);
    CHECK(m.disk == expected);
    SECTION("API failure") { m.io_ok = false; }
    SECTION("short write") { m.short_io = true; }
    CHECK(b->bdif->bwrite(b, buf, 0, 1) == EIO);
    CHECK(b->bdif->bwrite(b, buf, 1, 1) == EIO);
    CHECK(m.writes == 2);
    CHECK(ext4_block_fini(b) == EOK);
}

TEST_CASE("lwext4 reads a known file through the strict 4Kn adapter", "[partition][ext4]")
{
    uint32_t block = GENERATE(1024u, 4096u);
    constexpr size_t size = 8 * 1024 * 1024;
    MockPartition setup(512, 512, false, size);
    std::memset(setup.disk.data() + setup.base, 0, size);
    ext4_fs fs{};
    ext4_mkfs_info info{};
    info.block_size = block;
    info.len = size;
    info.journal = false;
    REQUIRE(ext4_mkfs(&fs, &setup.device, &info, F_SET_EXT4) == EOK);
    REQUIRE(ext4_device_register(&setup.device, "seed") == EOK);
    REQUIRE(ext4_mount("seed", "/seed/", false) == EOK);
    std::vector<uint8_t> expected(9001);
    for (size_t i = 0; i < expected.size(); ++i)
        expected[i] = static_cast<uint8_t>(i ^ (i >> 8));
    ext4_file file{};
    size_t done = 0;
    REQUIRE(ext4_fopen(&file, "/seed/known.bin", "wb") == EOK);
    REQUIRE(ext4_fwrite(&file, expected.data(), expected.size(), &done) == EOK);
    REQUIRE(done == expected.size());
    REQUIRE(ext4_fclose(&file) == EOK);
    REQUIRE(ext4_umount("/seed/") == EOK);
    REQUIRE(ext4_device_unregister("seed") == EOK);

    MockPartition m(4096, 4096, true, size);
    m.disk = setup.disk;
    REQUIRE(ext4_device_register(&m.device, "raw") == EOK);
    REQUIRE(ext4_mount("raw", "/raw/", true) == EOK);
    REQUIRE(ext4_fopen(&file, "/raw/known.bin", "rb") == EOK);
    std::vector<uint8_t> actual(expected.size());
    REQUIRE(ext4_fread(&file, actual.data(), actual.size(), &done) == EOK);
    CHECK(done == actual.size());
    CHECK(actual == expected);
    CHECK(ext4_fclose(&file) == EOK);
    CHECK(ext4_fopen(&file, "/raw/forbidden", "wb") == EROFS);
    CHECK(ext4_umount("/raw/") == EOK);
    CHECK(ext4_device_unregister("raw") == EOK);
    CHECK(m.writes == 0);
    CHECK(m.disk == setup.disk);
}
