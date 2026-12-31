/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include <bfscore/BlockDevice.h>

#include <errno.h>
#include <string.h>

#include <algorithm>


namespace bfscore {


// On-disk layout of disk_super_block, see bfs.h in the BFS sources.
static const uint32_t kSuperBlockOffset = 512;
static const uint32_t kMagic1 = 0x42465331;		// 'BFS1'
static const uint32_t kMagic2 = 0xdd121031;
static const uint32_t kMagic3 = 0x15b6830e;

static const uint32_t kMaxLogicalPartitions = 128;
static const uint32_t kMaxGPTEntries = 1024;
static const uint32_t kMaxAppleEntries = 256;
static const uint32_t kISOBlockSize = 2048;
static const uint64_t kMaxISOSearch = 64 * 1024 * 1024;
	// Every other disc is searched up to here, so this should not take long.


static uint32_t
read32(const uint8_t* data)
{
	return (uint32_t)data[0] | (uint32_t)data[1] << 8
		| (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}


static uint64_t
read64(const uint8_t* data)
{
	return read32(data) | (uint64_t)read32(data + 4) << 32;
}


static uint32_t
read32_big(const uint8_t* data)
{
	return __builtin_bswap32(read32(data));
}


static uint64_t
read64_big(const uint8_t* data)
{
	return __builtin_bswap64(read64(data));
}


static bool
parse_super_block(const uint8_t* block, FoundVolume& _volume)
{
	// BFS has the byte order of the system that initialized the volume.
	bool bigEndian = read32_big(block + 32) == kMagic1;
	uint32_t (*get32)(const uint8_t*) = bigEndian ? read32_big : read32;
	uint64_t (*get64)(const uint8_t*) = bigEndian ? read64_big : read64;

	if (get32(block + 32) != kMagic1 || get32(block + 68) != kMagic2
		|| get32(block + 112) != kMagic3) {
		return false;
	}

	uint32_t blockSize = get32(block + 40);
	uint64_t blockCount = get64(block + 48);
	if (blockSize < 1024 || blockSize > 8192
		|| (blockSize & (blockSize - 1)) != 0
		|| blockCount > INT64_MAX / blockSize) {
		return false;
	}

	// BFS shifts by these before it checks them. A block_run has 16 bits for
	// the block within its allocation group.
	uint32_t blockShift = get32(block + 44);
	uint32_t groupShift = get32(block + 76);
	if (blockShift > 13 || (1u << blockShift) != blockSize || groupShift < 1
		|| groupShift > 16) {
		return false;
	}

	_volume.name.assign((const char*)block, strnlen((const char*)block, 32));
	_volume.blockSize = blockSize;
	_volume.fsSize = blockCount * blockSize;
	_volume.dirty = get64(block + 96) != get64(block + 104);
	_volume.bigEndian = bigEndian;
	return true;
}


bool
ReadSuperBlock(BlockDevice& device, FoundVolume& _volume)
{
	uint8_t blocks[1024];
	if (device.ReadAt(0, blocks, sizeof(blocks)) != 0)
		return false;

	return parse_super_block(blocks + kSuperBlockOffset, _volume)
		|| parse_super_block(blocks, _volume);
}


static void
probe(BlockDevice& device, uint32_t partition, uint64_t offset, uint64_t size,
	std::vector<FoundVolume>& _volumes)
{
	if (offset >= device.Size())
		return;
	if (size > device.Size() - offset)
		size = device.Size() - offset;

	uint8_t blocks[1024];
	if (size < sizeof(blocks)
		|| device.ReadAt(offset, blocks, sizeof(blocks)) != 0) {
		return;
	}

	FoundVolume volume;
	if (!parse_super_block(blocks + kSuperBlockOffset, volume)
		&& !parse_super_block(blocks, volume)) {
		return;
	}

	volume.partition = partition;
	volume.offset = offset;
	volume.size = size;
	_volumes.push_back(volume);
}


/*!	The partition map of Macs with a PowerPC or 68k processor. */
static void
scan_apple(BlockDevice& device, uint32_t blockSize,
	std::vector<FoundVolume>& _volumes)
{
	// The first block describes the device, each following one a partition.
	uint32_t count = 1;
	for (uint32_t i = 1; i <= count; i++) {
		uint8_t entry[16];
		if (device.ReadAt((uint64_t)i * blockSize, entry, sizeof(entry)) != 0
			|| entry[0] != 'P' || entry[1] != 'M') {
			break;
		}
		if (i == 1)
			count = std::min(read32_big(entry + 4), kMaxAppleEntries);

		probe(device, i, (uint64_t)read32_big(entry + 8) * blockSize,
			(uint64_t)read32_big(entry + 12) * blockSize, _volumes);
	}
}


static bool
scan_gpt(BlockDevice& device, uint32_t sectorSize,
	std::vector<FoundVolume>& _volumes)
{
	uint8_t header[92];
	if (device.ReadAt(sectorSize, header, sizeof(header)) != 0
		|| memcmp(header, "EFI PART", 8) != 0) {
		return false;
	}

	uint64_t tableSector = read64(header + 72);
	uint32_t count = read32(header + 80);
	uint32_t entrySize = read32(header + 84);
	if (entrySize < 128 || entrySize > 4096 || count > kMaxGPTEntries
		|| tableSector > device.Size() / sectorSize) {
		return true;
	}

	for (uint32_t i = 0; i < count; i++) {
		uint8_t entry[48];
		if (device.ReadAt(tableSector * sectorSize + (uint64_t)i * entrySize,
				entry, sizeof(entry)) != 0) {
			break;
		}

		uint64_t first = read64(entry + 32);
		uint64_t last = read64(entry + 40);
		if (first == 0 || last < first || last >= device.Size() / sectorSize)
			continue;

		probe(device, i + 1, first * sectorSize,
			(last - first + 1) * sectorSize, _volumes);
	}
	return true;
}


static bool
is_extended(uint8_t type)
{
	return type == 0x05 || type == 0x0f || type == 0x85;
}


static void
scan_mbr(BlockDevice& device, uint32_t sectorSize,
	std::vector<FoundVolume>& _volumes)
{
	uint8_t sector[512];
	if (device.ReadAt(0, sector, sizeof(sector)) != 0 || sector[510] != 0x55
		|| sector[511] != 0xaa) {
		return;
	}

	uint64_t extendedStart = 0;
	for (uint32_t i = 0; i < 4; i++) {
		const uint8_t* entry = sector + 446 + i * 16;
		uint64_t start = read32(entry + 8);
		uint64_t count = read32(entry + 12);
		if (entry[4] == 0 || start == 0 || count == 0)
			continue;

		if (is_extended(entry[4])) {
			if (extendedStart == 0)
				extendedStart = start;
		} else {
			probe(device, i + 1, start * sectorSize, count * sectorSize,
				_volumes);
		}
	}

	// Each logical partition has its own table, which links to the next.
	uint64_t table = extendedStart;
	for (uint32_t i = 0; table != 0 && i < kMaxLogicalPartitions; i++) {
		if (device.ReadAt(table * sectorSize, sector, sizeof(sector)) != 0
			|| sector[510] != 0x55 || sector[511] != 0xaa) {
			break;
		}

		const uint8_t* entry = sector + 446;
		uint64_t start = read32(entry + 8);
		uint64_t count = read32(entry + 12);
		if (entry[4] != 0 && start != 0 && count != 0) {
			probe(device, i + 5, (table + start) * sectorSize,
				count * sectorSize, _volumes);
		}

		const uint8_t* link = entry + 16;
		uint64_t next = read32(link + 8);
		table = is_extended(link[4]) && next != 0 ? extendedStart + next : 0;
	}
}


/*!	Some BeOS CDs have an ISO 9660 file system for other systems, and the BFS
	volume in one of its files or behind it, without a partition for it.
*/
static void
scan_iso(BlockDevice& device, std::vector<FoundVolume>& _volumes)
{
	uint8_t descriptor[6];
	if (device.ReadAt(16 * kISOBlockSize, descriptor, sizeof(descriptor)) != 0
		|| memcmp(descriptor + 1, "CD001", 5) != 0) {
		return;
	}

	std::vector<uint8_t> buffer(512 * kISOBlockSize);
	uint64_t end = std::min(device.Size(), kMaxISOSearch);
	for (uint64_t offset = 0; offset < end; offset += buffer.size()) {
		size_t length = (size_t)std::min((uint64_t)buffer.size(),
			end - offset) / kISOBlockSize * kISOBlockSize;
		if (length == 0 || device.ReadAt(offset, buffer.data(), length) != 0)
			return;

		for (size_t i = 0; i < length; i += kISOBlockSize) {
			FoundVolume volume;
			if (!parse_super_block(&buffer[i + kSuperBlockOffset], volume)
				&& !parse_super_block(&buffer[i], volume)) {
				continue;
			}
			// It has to be complete, this could be any data.
			if (volume.fsSize > device.Size() - (offset + i))
				continue;

			volume.partition = 0;
			volume.offset = offset + i;
			volume.size = volume.fsSize;
			_volumes.push_back(volume);
			return;
		}
	}
}


static int
find_volumes(BlockDevice& device, std::vector<FoundVolume>& _volumes)
{

	uint8_t sector[512];
	int error = device.ReadAt(0, sector, sizeof(sector));
	if (error != 0)
		return error;

	// The boot block of a bare volume also ends like a partition table does,
	// with boot code in place of the entries.
	probe(device, 0, 0, device.Size(), _volumes);
	if (!_volumes.empty())
		return 0;

	for (uint32_t blockSize : {512, 2048}) {
		scan_apple(device, blockSize, _volumes);
		if (!_volumes.empty())
			return 0;
	}

	if (scan_gpt(device, 512, _volumes) || scan_gpt(device, 4096, _volumes))
		return 0;

	scan_mbr(device, 512, _volumes);
	if (_volumes.empty())
		scan_mbr(device, 4096, _volumes);
	return 0;
}


int
FindVolumes(BlockDevice& device, std::vector<FoundVolume>& _volumes)
{
	_volumes.clear();
	int error = find_volumes(device, _volumes);
	if (error == 0 && _volumes.empty())
		scan_iso(device, _volumes);
	return error;
}


}	// namespace bfscore
