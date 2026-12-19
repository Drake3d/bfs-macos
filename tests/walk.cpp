/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

/*!	Reads everything there is on a volume through bfscore, and prints how much
	of it could not be read. For trying damaged volumes.
*/

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <algorithm>
#include <set>

#include <bfscore/Volume.h>


using namespace bfscore;


static const uint64_t kMaxBytesPerNode = 8 * 1024 * 1024;


int
main(int argc, char** argv)
{
	if (argc != 2)
		return 2;

	std::shared_ptr<BlockDevice> device;
	std::vector<FoundVolume> volumes;
	int error = FileBlockDevice::Open(argv[1], device);
	if (error == 0)
		error = FindVolumes(*device, volumes);
	if (error != 0 || volumes.empty()) {
		fprintf(stderr, "no volume\n");
		return 0;
	}

	std::unique_ptr<Volume> volume;
	error = Volume::Mount(std::make_shared<SubDevice>(device,
		volumes[0].offset, volumes[0].size), volume);
	if (error != 0) {
		fprintf(stderr, "cannot mount: %s\n", strerror(error));
		return 0;
	}

	std::vector<uint8_t> buffer(65536);
	std::set<uint64_t> seen = {volume->RootID()};
	std::vector<uint64_t> pending = {volume->RootID()};
	uint32_t nodes = 0;
	uint32_t errors = 0;
	while (!pending.empty()) {
		uint64_t id = pending.back();
		pending.pop_back();
		nodes++;

		NodeInfo info;
		if (volume->GetNode(id, info) != 0) {
			errors++;
			continue;
		}

		std::vector<AttributeInfo> attributes;
		if (volume->ListAttributes(id, attributes) != 0)
			errors++;
		for (const AttributeInfo& attribute : attributes) {
			size_t length = buffer.size();
			if (volume->ReadAttribute(id, attribute.name.c_str(), 0,
					buffer.data(), length) != 0) {
				errors++;
			}
		}

		if (S_ISDIR(info.mode)) {
			std::vector<DirectoryEntry> entries;
			if (volume->ReadDirectory(id, entries) != 0)
				errors++;
			for (const DirectoryEntry& entry : entries) {
				uint64_t found;
				if (volume->Lookup(id, entry.name.c_str(), found) != 0)
					errors++;
				if (seen.insert(entry.id).second)
					pending.push_back(entry.id);
			}
		} else if (S_ISLNK(info.mode)) {
			std::string target;
			if (volume->ReadLink(id, target) != 0)
				errors++;
		} else if (S_ISREG(info.mode)) {
			uint64_t end = std::min(info.size, kMaxBytesPerNode);
			for (uint64_t position = 0; position < end;) {
				size_t length = buffer.size();
				if (volume->Read(id, position, buffer.data(), length) != 0) {
					errors++;
					break;
				}
				if (length == 0)
					break;
				position += length;
			}
		}
	}

	fprintf(stderr, "%" PRIu32 " nodes, %" PRIu32 " errors\n", nodes, errors);
	return 0;
}
