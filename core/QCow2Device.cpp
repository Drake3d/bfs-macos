/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

// Disk images of QEMU. See docs/interop/qcow2.rst in the sources of QEMU for
// the format. All numbers are big endian.

#include <bfscore/BlockDevice.h>

#include <errno.h>
#include <string.h>
#include <zlib.h>

#include <algorithm>
#include <map>
#include <mutex>


namespace bfscore {


static const uint32_t kMagic = 0x514649fb;		// 'QFI\xfb'
static const uint32_t kMinClusterBits = 9;
static const uint32_t kMaxClusterBits = 21;
static const uint64_t kMaxL1Bytes = 32 * 1024 * 1024;
static const size_t kMaxCachedTableBytes = 16 * 1024 * 1024;

static const uint64_t kIncompatibleDirty = 1 << 0;
static const uint64_t kIncompatibleCorrupt = 1 << 1;
	// Both are about the reference counts, which are not needed for reading.

static const uint64_t kOffsetMask = 0x00fffffffffffe00ULL;
static const uint64_t kCompressed = 1ULL << 62;
static const uint64_t kZero = 1;


static uint32_t
read32(const uint8_t* data)
{
	uint32_t value;
	memcpy(&value, data, sizeof(value));
	return __builtin_bswap32(value);
}


static uint64_t
read64(const uint8_t* data)
{
	uint64_t value;
	memcpy(&value, data, sizeof(value));
	return __builtin_bswap64(value);
}


class QCow2Device : public BlockDevice {
public:
	static	int					Open(std::shared_ptr<BlockDevice> file,
									const uint8_t* header,
									std::shared_ptr<BlockDevice>& _device);

	virtual	uint64_t			Size() const { return fSize; }
	virtual	int					ReadAt(uint64_t position, void* buffer,
									size_t length);

private:
	typedef std::vector<uint8_t> Buffer;

			int					_ReadFile(uint64_t position, void* buffer,
									size_t length);
			int					_FindCluster(uint64_t index, uint64_t& _entry);
			int					_ReadCompressed(uint64_t entry);

			std::shared_ptr<BlockDevice> fFile;
			uint64_t			fSize;
			uint32_t			fClusterBits;
			uint32_t			fVersion;
			Buffer				fL1Table;

			std::mutex			fLock;
									// protects everything below
			std::map<uint64_t, Buffer> fL2Tables;
			uint64_t			fUnpackedEntry;
			Buffer				fUnpacked;
};


int
QCow2Device::Open(std::shared_ptr<BlockDevice> file, const uint8_t* header,
	std::shared_ptr<BlockDevice>& _device)
{
	std::shared_ptr<QCow2Device> device(new QCow2Device);
	device->fFile = file;
	device->fVersion = read32(header + 4);
	device->fClusterBits = read32(header + 20);
	device->fSize = read64(header + 24);
	device->fUnpackedEntry = 0;

	if (device->fVersion != 2 && device->fVersion != 3)
		return ENOTSUP;
	// The rest of the data would be in another file, or it is encrypted.
	if (read64(header + 8) != 0 || read32(header + 32) != 0)
		return ENOTSUP;
	// This also excludes other kinds of compression and extended L2 entries.
	if (device->fVersion == 3 && (read64(header + 72)
			& ~(kIncompatibleDirty | kIncompatibleCorrupt)) != 0) {
		return ENOTSUP;
	}

	uint32_t clusterBits = device->fClusterBits;
	if (clusterBits < kMinClusterBits || clusterBits > kMaxClusterBits
		|| device->fSize > INT64_MAX) {
		return EINVAL;
	}

	// An L1 entry is for a cluster full of L2 entries, of 8 bytes each.
	uint32_t l1Shift = clusterBits + clusterBits - 3;
	uint64_t l1Bytes = ((device->fSize >> l1Shift)
		+ ((device->fSize & ((1ULL << l1Shift) - 1)) != 0 ? 1 : 0)) * 8;
	if (l1Bytes > kMaxL1Bytes || l1Bytes / 8 > read32(header + 36))
		return EINVAL;
	uint64_t l1Offset = read64(header + 40);
	if (l1Offset > file->Size() || l1Bytes > file->Size() - l1Offset)
		return EINVAL;

	device->fL1Table.resize(l1Bytes);
	int error = file->ReadAt(l1Offset, device->fL1Table.data(), l1Bytes);
	if (error == 0)
		_device = device;
	return error;
}


int
QCow2Device::ReadAt(uint64_t position, void* _buffer, size_t length)
{
	if (position > fSize || length > fSize - position)
		return EINVAL;

	uint8_t* buffer = (uint8_t*)_buffer;
	std::lock_guard<std::mutex> locker(fLock);

	while (length > 0) {
		uint64_t clusterSize = 1ULL << fClusterBits;
		uint64_t inCluster = position & (clusterSize - 1);
		size_t toRead = (size_t)std::min((uint64_t)length,
			clusterSize - inCluster);

		uint64_t entry;
		int error = _FindCluster(position >> fClusterBits, entry);
		if (error != 0)
			return error;

		if ((entry & kCompressed) != 0) {
			error = _ReadCompressed(entry);
			if (error == 0)
				memcpy(buffer, fUnpacked.data() + inCluster, toRead);
		} else if ((entry & kOffsetMask) == 0
			|| (fVersion >= 3 && (entry & kZero) != 0)) {
			memset(buffer, 0, toRead);
		} else {
			uint64_t offset = entry & kOffsetMask;
			error = (offset & (clusterSize - 1)) != 0 ? EIO
				: _ReadFile(offset + inCluster, buffer, toRead);
		}
		if (error != 0)
			return error;

		position += toRead;
		buffer += toRead;
		length -= toRead;
	}
	return 0;
}


/*!	The file can end within its last cluster, what is missing is zero. */
int
QCow2Device::_ReadFile(uint64_t position, void* buffer, size_t length)
{
	uint64_t size = fFile->Size();
	if (position >= size)
		return EIO;
	size_t available = (size_t)std::min((uint64_t)length, size - position);
	memset((uint8_t*)buffer + available, 0, length - available);
	return fFile->ReadAt(position, buffer, available);
}


/*!	Gets the L2 entry of a cluster, 0 if there is none. */
int
QCow2Device::_FindCluster(uint64_t index, uint64_t& _entry)
{
	uint32_t l2Bits = fClusterBits - 3;
	uint64_t l1Index = index >> l2Bits;
	if (l1Index >= fL1Table.size() / 8)
		return EIO;

	_entry = 0;
	uint64_t offset = read64(&fL1Table[l1Index * 8]) & kOffsetMask;
	if (offset == 0)
		return 0;

	uint64_t clusterSize = 1ULL << fClusterBits;
	if ((offset & (clusterSize - 1)) != 0)
		return EIO;

	auto found = fL2Tables.find(offset);
	if (found == fL2Tables.end()) {
		Buffer table(clusterSize);
		int error = _ReadFile(offset, table.data(), table.size());
		if (error != 0)
			return error;
		if ((fL2Tables.size() + 1) * clusterSize > kMaxCachedTableBytes)
			fL2Tables.clear();
		found = fL2Tables.emplace(offset, std::move(table)).first;
	}

	_entry = read64(&found->second[(index & ((1ULL << l2Bits) - 1)) * 8]);
	return 0;
}


/*!	Unpacks a cluster to fUnpacked, unless it is there already. */
int
QCow2Device::_ReadCompressed(uint64_t entry)
{
	if (fUnpackedEntry == entry)
		return 0;

	// The size is in sectors, of which the first one counts from the offset.
	uint32_t offsetBits = 62 - (fClusterBits - 8);
	uint64_t offset = entry & ((1ULL << offsetBits) - 1);
	uint64_t sectors = ((entry & (kCompressed - 1)) >> offsetBits) + 1;
	Buffer packed(sectors * 512 - (offset & 511));
	int error = _ReadFile(offset, packed.data(), packed.size());
	if (error != 0)
		return error;

	fUnpackedEntry = 0;
	fUnpacked.resize((size_t)1 << fClusterBits);

	z_stream stream = {};
	if (inflateInit2(&stream, -12) != Z_OK)
		return ENOMEM;
	stream.next_in = packed.data();
	stream.avail_in = (uInt)packed.size();
	stream.next_out = fUnpacked.data();
	stream.avail_out = (uInt)fUnpacked.size();
	int status = inflate(&stream, Z_FINISH);
	bool complete = stream.avail_out == 0
		&& (status == Z_STREAM_END || status == Z_BUF_ERROR || status == Z_OK);
	inflateEnd(&stream);
	if (!complete)
		return EIO;

	fUnpackedEntry = entry;
	return 0;
}


// #pragma mark -


int
OpenImage(const char* path, std::shared_ptr<BlockDevice>& _device)
{
	std::shared_ptr<BlockDevice> file;
	int error = FileBlockDevice::Open(path, file);
	if (error != 0)
		return error;

	uint8_t header[104] = {};
	if (file->Size() >= sizeof(header)
		&& file->ReadAt(0, header, sizeof(header)) == 0
		&& read32(header) == kMagic) {
		return QCow2Device::Open(file, header, _device);
	}

	_device = file;
	return 0;
}


}	// namespace bfscore
