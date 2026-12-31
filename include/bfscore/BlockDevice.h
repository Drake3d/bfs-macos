/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef BFSCORE_BLOCK_DEVICE_H
#define BFSCORE_BLOCK_DEVICE_H


#include <stddef.h>
#include <stdint.h>

#include <memory>
#include <string>
#include <vector>


namespace bfscore {


/*!	Where the file system gets its data from. There is no way to write: what
	BFS writes while it replays a journal stays in memory.

	A front end that does not get at the disk through a file descriptor (an
	FSKit module with its FSBlockDeviceResource) only has to implement this.
*/
class BlockDevice {
public:
	virtual						~BlockDevice() {}

	virtual	uint64_t			Size() const = 0;
	virtual	int					ReadAt(uint64_t position, void* buffer,
									size_t length) = 0;
									// reads everything or returns an errno
};


/*!	An image file or a disk device, always opened read-only. */
class FileBlockDevice : public BlockDevice {
public:
	static	int					Open(const char* path,
									std::shared_ptr<BlockDevice>& _device);
	virtual						~FileBlockDevice();

	virtual	uint64_t			Size() const { return fSize; }
	virtual	int					ReadAt(uint64_t position, void* buffer,
									size_t length);

private:
								FileBlockDevice(int fd, uint64_t size,
									uint32_t alignment);

			int					_ReadRaw(uint64_t position, void* buffer,
									size_t length);

			int					fFD;
			uint64_t			fSize;
			uint32_t			fAlignment;
									// raw devices only do whole sectors
};


/*!	Opens an image file or a disk device, or what is in an image of QEMU
	(QCOW2). Images that need another file, or are encrypted, are not supported.
*/
int OpenImage(const char* path, std::shared_ptr<BlockDevice>& _device);


/*!	A part of another device, such as a partition of a disk image. */
class SubDevice : public BlockDevice {
public:
								SubDevice(std::shared_ptr<BlockDevice> parent,
									uint64_t offset, uint64_t size);

	virtual	uint64_t			Size() const { return fSize; }
	virtual	int					ReadAt(uint64_t position, void* buffer,
									size_t length);

private:
			std::shared_ptr<BlockDevice> fParent;
			uint64_t			fOffset;
			uint64_t			fSize;
};


struct FoundVolume {
	uint32_t	partition;		// 0 if the volume is not in a partition
	uint64_t	offset;
	uint64_t	size;
	std::string	name;
	uint64_t	fsSize;
	uint32_t	blockSize;
	bool		dirty;			// the journal has not been replayed
	bool		bigEndian;		// from BeOS for PowerPC
};


/*!	Reads the BFS superblock of \a device. Returns false if there is none. */
bool ReadSuperBlock(BlockDevice& device, FoundVolume& _volume);

/*!	Looks for BFS volumes on the bare device and in its partitions (Apple
	partition map, GPT, or MBR). BeOS CDs can also have one after the start of
	an ISO 9660 file system.
*/
int FindVolumes(BlockDevice& device, std::vector<FoundVolume>& _volumes);


}	// namespace bfscore


#endif	// BFSCORE_BLOCK_DEVICE_H
