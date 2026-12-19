/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include <bfscore/BlockDevice.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>


namespace bfscore {


static const uint32_t kMaxAlignment = 65536;


int
FileBlockDevice::Open(const char* path, std::shared_ptr<BlockDevice>& _device)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;

	struct stat st;
	if (fstat(fd, &st) != 0) {
		int error = errno;
		close(fd);
		return error;
	}

	uint64_t size = 0;
	uint32_t alignment = 1;
	if (S_ISREG(st.st_mode)) {
		size = st.st_size;
	} else if (S_ISBLK(st.st_mode) || S_ISCHR(st.st_mode)) {
		uint64_t blockCount;
		uint32_t blockSize;
		if (ioctl(fd, DKIOCGETBLOCKCOUNT, &blockCount) != 0
			|| ioctl(fd, DKIOCGETBLOCKSIZE, &blockSize) != 0) {
			int error = errno;
			close(fd);
			return error;
		}
		if (blockSize == 0 || blockSize > kMaxAlignment
			|| blockCount > UINT64_MAX / blockSize) {
			close(fd);
			return EINVAL;
		}
		size = blockCount * blockSize;
		alignment = blockSize;
	} else {
		close(fd);
		return S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
	}

	_device.reset(new FileBlockDevice(fd, size, alignment));
	return 0;
}


FileBlockDevice::FileBlockDevice(int fd, uint64_t size, uint32_t alignment)
	:
	fFD(fd),
	fSize(size),
	fAlignment(alignment)
{
}


FileBlockDevice::~FileBlockDevice()
{
	close(fFD);
}


int
FileBlockDevice::ReadAt(uint64_t position, void* buffer, size_t length)
{
	if (position > fSize || length > fSize - position)
		return EINVAL;

	if (position % fAlignment == 0 && length % fAlignment == 0)
		return _ReadRaw(position, buffer, length);

	uint64_t start = position - position % fAlignment;
	uint64_t end = position + length;
	if (end % fAlignment != 0)
		end += fAlignment - end % fAlignment;

	std::vector<uint8_t> bounce(end - start);
	int error = _ReadRaw(start, bounce.data(), bounce.size());
	if (error == 0)
		memcpy(buffer, bounce.data() + (position - start), length);
	return error;
}


int
FileBlockDevice::_ReadRaw(uint64_t position, void* buffer, size_t length)
{
	uint8_t* target = (uint8_t*)buffer;
	while (length > 0) {
		ssize_t bytesRead = pread(fFD, target, length, position);
		if (bytesRead < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		if (bytesRead == 0)
			return EIO;

		target += bytesRead;
		position += bytesRead;
		length -= bytesRead;
	}
	return 0;
}


// #pragma mark -


SubDevice::SubDevice(std::shared_ptr<BlockDevice> parent, uint64_t offset,
	uint64_t size)
	:
	fParent(parent),
	fOffset(std::min(offset, parent->Size())),
	fSize(std::min(size, parent->Size() - fOffset))
{
}


int
SubDevice::ReadAt(uint64_t position, void* buffer, size_t length)
{
	if (position > fSize || length > fSize - position)
		return EINVAL;
	return fParent->ReadAt(fOffset + position, buffer, length);
}


}	// namespace bfscore
