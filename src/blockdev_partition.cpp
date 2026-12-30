// Ext4Windows — Mount ext4 partitions as Windows drive letters
// Copyright (C) 2026 Mateus Cruz
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, see <https://www.gnu.org/licenses/>.

#include "partition_io.hpp"

#include <windows.h>
#include <winioctl.h>
#include <string>

static bool query_geometry(HANDLE h, PartitionGeometry& g)
{
    GET_LENGTH_INFORMATION length{};
    DISK_GEOMETRY disk{};
    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageAccessAlignmentProperty;
    query.QueryType = PropertyStandardQuery;
    STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR alignment{};
    DWORD returned = 0;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
            &length, sizeof(length), &returned, nullptr) || returned != sizeof(length) ||
        !DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
            &disk, sizeof(disk), &returned, nullptr) || returned != sizeof(disk) ||
        !DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
            &alignment, sizeof(alignment), &returned, nullptr) ||
        returned != sizeof(alignment) || alignment.Size != returned ||
        alignment.Version != sizeof(alignment) ||
        alignment.BytesPerLogicalSector != disk.BytesPerSector)
        return false;

    g = {length.Length.QuadPart, alignment.BytesPerLogicalSector,
         alignment.BytesPerPhysicalSector};
    return g.valid() && alignment.BytesOffsetForSectorAlignment < g.physical &&
           alignment.BytesOffsetForSectorAlignment % g.logical == 0;
}

void* open_partition_handle(const wchar_t* path, bool read_only)
{
    auto open = [path](DWORD access) {
        return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
    };
    HANDLE h = open(GENERIC_READ);
    if (h == INVALID_HANDLE_VALUE || read_only)
        return h;

    // Never request write access for known 4Kn media, even in the elevated
    // helper. Pass its read handle through so open() can report EROFS.
    PartitionGeometry g{};
    if (!query_geometry(h, g)) {
        CloseHandle(h);
        return INVALID_HANDLE_VALUE;
    }
    if (g.logical == 4096)
        return h;
    CloseHandle(h);
    return open(GENERIC_READ | GENERIC_WRITE);
}

class WindowsPartition final : public PartitionIO {
public:
    WindowsPartition(const wchar_t* path, HANDLE h, bool read_only)
        : PartitionIO(read_only), path_(path), handle_(h) {}

    ~WindowsPartition() override
    {
        if (handle_ != INVALID_HANDLE_VALUE)
            CloseHandle(handle_);
    }

private:
    // Hold the same handle across probe/remount. In particular a handle
    // duplicated from the elevated helper cannot be reopened by path.
    std::wstring path_;
    HANDLE handle_;

    bool query(PartitionGeometry& g) override
    {
        if (handle_ == INVALID_HANDLE_VALUE && !path_.empty())
            handle_ = open_partition_handle(path_.c_str(), read_only_);
        return handle_ != INVALID_HANDLE_VALUE && query_geometry(handle_, g);
    }

    bool raw_io(bool write, int64_t offset, void* buffer,
                uint32_t length, uint32_t& done) override
    {
        LARGE_INTEGER pos{};
        pos.QuadPart = offset;
        if (!SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN)) {
            dbg("partition seek failed err=%lu", GetLastError());
            return false;
        }
        DWORD transferred = 0;
        BOOL ok = write ? WriteFile(handle_, buffer, length, &transferred, nullptr)
                        : ReadFile(handle_, buffer, length, &transferred, nullptr);
        if (!ok)
            dbg("partition %s failed err=%lu", write ? "write" : "read", GetLastError());
        done = transferred;
        return ok != FALSE;
    }
};

ext4_blockdev* create_partition_blockdev(const wchar_t* path, bool read_only)
{
    return &(new WindowsPartition(path, INVALID_HANDLE_VALUE, read_only))->device;
}

ext4_blockdev* create_partition_blockdev_from_handle(void* handle, bool read_only)
{
    return &(new WindowsPartition(L"", handle, read_only))->device;
}

void destroy_partition_blockdev(ext4_blockdev* bdev)
{
    if (bdev)
        delete PartitionIO::from(bdev);
}
