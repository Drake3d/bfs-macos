/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef BFSCORE_VOLUME_H
#define BFSCORE_VOLUME_H


#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include <memory>
#include <string>
#include <vector>

#include "BlockDevice.h"


namespace bfscore {


struct NodeInfo {
	uint64_t	id;
	mode_t		mode;			// file type and permissions, as in <sys/stat.h>
	uint32_t	links;
	uint32_t	uid;
	uint32_t	gid;
	uint64_t	size;
	uint64_t	allocated;		// in bytes
	timespec	accessTime;
	timespec	modificationTime;
	timespec	changeTime;
	timespec	creationTime;
};


struct DirectoryEntry {
	std::string	name;
	uint64_t	id;
};


struct AttributeInfo {
	std::string	name;
	uint32_t	type;			// a Haiku type code, such as 'CSTR'
	uint64_t	size;
};


struct VolumeInfo {
	std::string	name;
	uint32_t	blockSize;
	uint64_t	totalBlocks;
	uint64_t	freeBlocks;
	bool		journalReplayed;	// was dirty, replayed in memory
	bool		journalDamaged;		// was dirty, and could not be replayed
};


/*!	A mounted BFS volume, read-only. Nodes are named by their inode number.

	All methods return 0 or an errno. They may be called from any thread;
	the file system code underneath is made for one thread, so a process
	wide lock serializes them.
*/
class Volume {
public:
	static	int					Mount(std::shared_ptr<BlockDevice> device,
									std::unique_ptr<Volume>& _volume);
								~Volume();

			uint64_t			RootID() const { return fRootID; }
			const VolumeInfo&	Info() const { return fInfo; }

			int					GetNode(uint64_t id, NodeInfo& _info);
			int					Lookup(uint64_t directory, const char* name,
									uint64_t& _id);
			int					ReadDirectory(uint64_t directory,
									std::vector<DirectoryEntry>& _entries);
									// includes "." and ".."
			int					Read(uint64_t id, uint64_t position,
									void* buffer, size_t& _length);
			int					ReadLink(uint64_t id, std::string& _target);

			int					ListAttributes(uint64_t id,
									std::vector<AttributeInfo>& _attributes);
			int					ReadAttribute(uint64_t id, const char* name,
									uint64_t position, void* buffer,
									size_t& _length);

private:
								Volume();

			int					_Mount(uint32_t flags);
			int					_Unmount();

			const char*			fFileSystem;
			std::string			fDeviceName;
			std::string			fMountPoint;
			int32_t				fMountID;
			uint64_t			fRootID;
			VolumeInfo			fInfo;
};


}	// namespace bfscore


#endif	// BFSCORE_VOLUME_H
