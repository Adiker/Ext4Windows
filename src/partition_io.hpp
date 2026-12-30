// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "blockdev_partition.hpp"
#include "debug_log.hpp"
#include <cstring>
#include <new>

extern "C" {
#include <ext4_errno.h>
}

struct PartitionGeometry {
    int64_t length;
    uint32_t logical;
    uint32_t physical;

    bool valid() const
    {
        return (logical == 512 || logical == 4096) &&
               (physical == 512 || physical == 4096) && physical >= logical &&
               length > 0 && length % logical == 0;
    }
};

// lwext4 requires ph_bsize to divide the filesystem block size (possibly
// 1 KiB). Keep its addressing unit independent of the raw sector size.
// All offsets are relative to the partition handle, including byte 1024.
class PartitionIO {
public:
    explicit PartitionIO(bool read_only) : read_only_(read_only)
    {
        device.bdif = &iface_;
        iface_.p_user = this;
        iface_.ph_bsize = unit;
        iface_.ph_bbuf = scratch_;
        iface_.open = [](ext4_blockdev* b) { return from(b)->open(); };
        iface_.close = [](ext4_blockdev* b) {
            from(b)->active_ = false;
            return EOK;
        };
        iface_.bread = [](ext4_blockdev* b, void* buf, uint64_t id, uint32_t count) {
            return from(b)->transfer(buf, nullptr, id, count);
        };
        iface_.bwrite = [](ext4_blockdev* b, const void* buf, uint64_t id, uint32_t count) {
            if (from(b)->read_only_ || from(b)->geometry_.logical != unit)
                return EROFS;
            return from(b)->transfer(nullptr, buf, id, count);
        };
    }

    PartitionIO(const PartitionIO&) = delete;
    PartitionIO& operator=(const PartitionIO&) = delete;
    virtual ~PartitionIO() = default;

    static PartitionIO* from(ext4_blockdev* b)
    {
        return static_cast<PartitionIO*>(b->bdif->p_user);
    }

    ext4_blockdev device{};

protected:
    virtual bool query(PartitionGeometry& g) = 0;
    virtual bool raw_io(bool write, int64_t offset, void* buffer,
                        uint32_t length, uint32_t& done) = 0;
    const bool read_only_;

private:
    static constexpr uint32_t unit = 512;
    ext4_blockdev_iface iface_{};
    uint8_t scratch_[unit]{};
    PartitionGeometry geometry_{};
    bool active_ = false;
    bool failed_ = false;

    int open()
    {
        active_ = false;
        PartitionGeometry g{};
        if (failed_ || !query(g) || !g.valid()) {
            dbg("part_open: cannot verify partition length and sector sizes");
            return EIO;
        }
        if (!read_only_ && g.logical != unit) {
            dbg("part_open: 4Kn requires read-only mode");
            return EROFS;
        }
        // Recheck the same handle across the safety probe and RW remount.
        if (geometry_.length && (geometry_.length != g.length ||
            geometry_.logical != g.logical || geometry_.physical != g.physical))
            return EIO;

        geometry_ = g;
        device.part_offset = 0;
        device.part_size = static_cast<uint64_t>(g.length);
        iface_.ph_bcnt = device.part_size / unit;
        active_ = true;
        dbg("part_open: size=%llu logical=%u physical=%u read_only=%d",
            static_cast<unsigned long long>(device.part_size), g.logical, g.physical,
            static_cast<int>(read_only_));
        return EOK;
    }

    int transfer(void* out, const void* in, uint64_t id, uint32_t count)
    {
        // Check in blocks before multiplying. The verified length fits a
        // signed Windows seek and is an exact multiple of a logical sector.
        if (!active_ || failed_ || (!out && !in) || !count ||
            id >= iface_.ph_bcnt || count > iface_.ph_bcnt - id)
            return EIO;

        const uint64_t start = id * unit;
        const uint64_t bytes = uint64_t(count) * unit;
        const uint64_t sector = geometry_.logical;
        const uint64_t skip = start % sector;
        const uint64_t offset = start - skip;
        const uint64_t span = (skip + bytes + sector - 1) / sector * sector;
        if (span > UINT32_MAX || span > device.part_size - offset ||
            (in && (skip || span != bytes)))
            return EIO;

        // Only reads can expand. Never expose a partial read to lwext4.
        const auto alignment = std::align_val_t(geometry_.physical);
        auto* buffer = static_cast<uint8_t*>(
            ::operator new(static_cast<size_t>(span), alignment, std::nothrow));
        if (!buffer)
            return ENOMEM;
        if (in)
            std::memcpy(buffer, in, static_cast<size_t>(bytes));
        uint32_t done = 0;
        bool ok = raw_io(in != nullptr, static_cast<int64_t>(offset), buffer,
                         static_cast<uint32_t>(span), done) && done == span;
        if (!ok) {
            failed_ = true; // do not retry an uncertain transfer, even on close
            dbg("partition I/O failed at %llu: requested %u, completed %u",
                static_cast<unsigned long long>(offset), static_cast<uint32_t>(span), done);
        } else if (out) {
            std::memcpy(out, buffer + skip, static_cast<size_t>(bytes));
        }
        ::operator delete(buffer, alignment);
        return ok ? EOK : EIO;
    }
};
