/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

/*!	The fssh_*() I/O functions the file system code uses, on top of
	BlockDevice. This takes the place of fcntl.cpp, partition_support.cpp,
	stat.cpp, uio.cpp and unistd.cpp of fs_shell, which work on file
	descriptors of the host.

	Like all of the file system code, this relies on the lock of Volume.
*/

#include "DeviceHost.h"

#include <string.h>

#include <algorithm>
#include <map>
#include <unordered_map>

#include "fssh_errno.h"
#include "fssh_errors.h"
#include "fssh_fcntl.h"
#include "fssh_stat.h"
#include "fssh_uio.h"
#include "fssh_unistd.h"


namespace bfscore {


/*!	A device whose writes stay in memory. */
class OverlayDevice : public BlockDevice {
public:
	OverlayDevice(std::shared_ptr<BlockDevice> base)
		:
		fBase(base)
	{
	}

	virtual uint64_t Size() const
	{
		return fBase->Size();
	}

	virtual int ReadAt(uint64_t position, void* buffer, size_t length)
	{
		int error = fBase->ReadAt(position, buffer, length);
		if (error != 0 || fChunks.empty())
			return error;

		_ForEachChunk(position, length,
			[&](uint64_t index, size_t offset, size_t done, size_t count) {
				auto found = fChunks.find(index);
				if (found != fChunks.end()) {
					memcpy((uint8_t*)buffer + done,
						found->second.get() + offset, count);
				}
				return 0;
			});
		return 0;
	}

	int WriteAt(uint64_t position, const void* buffer, size_t length)
	{
		return _ForEachChunk(position, length,
			[&](uint64_t index, size_t offset, size_t done, size_t count) {
				std::unique_ptr<uint8_t[]>& chunk = fChunks[index];
				if (!chunk) {
					std::unique_ptr<uint8_t[]> data(new uint8_t[kChunkSize]());
					uint64_t start = index * kChunkSize;
					size_t available = std::min<uint64_t>(kChunkSize,
						Size() - start);
					int error = fBase->ReadAt(start, data.get(), available);
					if (error != 0) {
						fChunks.erase(index);
						return error;
					}
					chunk = std::move(data);
				}
				memcpy(chunk.get() + offset, (const uint8_t*)buffer + done,
					count);
				return 0;
			});
	}

private:
	static const size_t kChunkSize = 4096;

	template<typename Function>
	int _ForEachChunk(uint64_t position, size_t length, Function function)
	{
		size_t done = 0;
		while (done < length) {
			uint64_t index = (position + done) / kChunkSize;
			size_t offset = (position + done) % kChunkSize;
			size_t count = std::min(kChunkSize - offset, length - done);
			int error = function(index, offset, done, count);
			if (error != 0)
				return error;
			done += count;
		}
		return 0;
	}

	std::shared_ptr<BlockDevice> fBase;
	std::unordered_map<uint64_t, std::unique_ptr<uint8_t[]>> fChunks;
};


typedef std::shared_ptr<OverlayDevice> DeviceRef;

static std::map<std::string, DeviceRef> sDevices;
static std::map<int, DeviceRef> sDescriptors;
static uint32_t sNextDevice = 0;


std::string
AddDevice(std::shared_ptr<BlockDevice> device)
{
	std::string name = "/bfscore-device-" + std::to_string(sNextDevice++);
	sDevices[name] = std::make_shared<OverlayDevice>(device);
	return name;
}


void
RemoveDevice(const std::string& name)
{
	sDevices.erase(name);
}


std::shared_ptr<BlockDevice>
DeviceWithChanges(const std::string& name)
{
	auto found = sDevices.find(name);
	return found != sDevices.end() ? found->second : nullptr;
}


static int
add_descriptor(const DeviceRef& device)
{
	int fd = 0;
	while (sDescriptors.count(fd) != 0)
		fd++;
	sDescriptors[fd] = device;
	return fd;
}


static OverlayDevice*
device_for(int fd)
{
	auto found = sDescriptors.find(fd);
	if (found != sDescriptors.end())
		return found->second.get();

	fssh_set_errno(FSSH_B_FILE_ERROR);
	return NULL;
}


/*!	Reads or writes up to the end of the device, like pread() does. */
static fssh_ssize_t
transfer(int fd, fssh_off_t pos, void* buffer, fssh_size_t count, bool write)
{
	OverlayDevice* device = device_for(fd);
	if (device == NULL)
		return -1;
	if (pos < 0) {
		fssh_set_errno(FSSH_B_BAD_VALUE);
		return -1;
	}
	if ((uint64_t)pos >= device->Size())
		return 0;

	count = std::min<uint64_t>(count, device->Size() - pos);
	int error = write ? device->WriteAt(pos, buffer, count)
		: device->ReadAt(pos, buffer, count);
	if (error != 0) {
		fssh_set_errno(FSSH_B_IO_ERROR);
		return -1;
	}
	return count;
}


static fssh_ssize_t
transfer_vecs(int fd, fssh_off_t pos, const struct fssh_iovec* vecs, int count,
	bool write)
{
	fssh_ssize_t total = 0;
	for (int i = 0; i < count; i++) {
		fssh_ssize_t done = transfer(fd, pos + total, vecs[i].iov_base,
			vecs[i].iov_len, write);
		if (done < 0)
			return done;
		total += done;
		if ((fssh_size_t)done < vecs[i].iov_len)
			break;
	}
	return total;
}


}	// namespace bfscore


using namespace bfscore;


int
fssh_open(const char* path, int openMode, ...)
{
	auto found = sDevices.find(path);
	if (found == sDevices.end()) {
		// Also the way to keep driver_settings.cpp from reading files of the
		// host.
		fssh_set_errno(FSSH_B_ENTRY_NOT_FOUND);
		return -1;
	}
	return add_descriptor(found->second);
}


int
fssh_close(int fd)
{
	if (device_for(fd) == NULL)
		return -1;
	sDescriptors.erase(fd);
	return 0;
}


int
fssh_dup(int fd)
{
	if (device_for(fd) == NULL)
		return -1;
	return add_descriptor(DeviceRef(sDescriptors[fd]));
}


int
fssh_fstat(int fd, struct fssh_stat* st)
{
	OverlayDevice* device = device_for(fd);
	if (device == NULL)
		return -1;

	memset(st, 0, sizeof(*st));
	st->fssh_st_mode = FSSH_S_IFREG | 0400;
	st->fssh_st_nlink = 1;
	st->fssh_st_size = device->Size();
	return 0;
}


int
fssh_ioctl(int fd, unsigned long op, ...)
{
	// DeviceOpener asks for the geometry, and uses fssh_fstat() without it.
	fssh_set_errno(FSSH_B_BAD_VALUE);
	return -1;
}


fssh_ssize_t
fssh_read(int fd, void* buffer, fssh_size_t count)
{
	// Only for settings files, which fssh_open() does not open.
	fssh_set_errno(FSSH_B_UNSUPPORTED);
	return -1;
}


fssh_ssize_t
fssh_read_pos(int fd, fssh_off_t pos, void* buffer, fssh_size_t count)
{
	return transfer(fd, pos, buffer, count, false);
}


fssh_ssize_t
fssh_write_pos(int fd, fssh_off_t pos, const void* buffer, fssh_size_t count)
{
	return transfer(fd, pos, (void*)buffer, count, true);
}


fssh_ssize_t
fssh_readv_pos(int fd, fssh_off_t pos, const struct fssh_iovec* vecs, int count)
{
	return transfer_vecs(fd, pos, vecs, count, false);
}


fssh_ssize_t
fssh_writev_pos(int fd, fssh_off_t pos, const struct fssh_iovec* vecs,
	int count)
{
	return transfer_vecs(fd, pos, vecs, count, true);
}


fssh_uid_t
fssh_getuid(void)
{
	return 0;
}


fssh_uid_t
fssh_geteuid(void)
{
	// Whoever can read the device can read all of it; access is up to the
	// front end.
	return 0;
}


fssh_gid_t
fssh_getgid(void)
{
	return 0;
}


fssh_gid_t
fssh_getegid(void)
{
	return 0;
}
