/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include "NFSServer.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

#include "Names.h"


using namespace bfscore;


static const size_t kMaxCallSize = 128 * 1024;
static const uint32_t kMaxReadSize = 1024 * 1024;
static const uint32_t kPreferredReadSize = 256 * 1024;
static const uint32_t kDirectorySize = 64 * 1024;
static const size_t kMaxNameLength = 255;
static const size_t kMaxListings = 64;
static const uint32_t kMaxConnections = 16;

static const size_t kSecretSize = 16;
static const size_t kHandleSize = kSecretSize + 8;
static const size_t kMaxHandleSize = 64;

// RPC
enum {
	kCall					= 0,
	kReply					= 1,
	kRPCVersion				= 2,

	kAccepted				= 0,
	kDenied					= 1,

	kSuccess				= 0,
	kProgramUnavailable		= 1,
	kProgramMismatch		= 2,
	kProcedureUnavailable	= 3,
	kGarbageArguments		= 4,

	kRPCMismatch			= 0,
	kAuthError				= 1,
	kAuthTooWeak			= 5,

	kAuthNone				= 0,
	kAuthSys				= 1,

	kNFSProgram				= 100003,
	kMountProgram			= 100005,
	kProtocolVersion		= 3		// of both programs
};

// NFS errors without a matching errno
enum {
	kErrorBadHandle			= 10001,
	kErrorTooSmall			= 10005
};

// ACCESS rights
enum {
	kAccessRead				= 0x01,
	kAccessLookup			= 0x02,
	kAccessExecute			= 0x20
};


static uint32_t
to_nfs_error(int error)
{
	switch (error) {
		case 0:
		case EPERM:
		case ENOENT:
		case EIO:
		case ENXIO:
		case EACCES:
		case ENOTDIR:
		case EISDIR:
		case EINVAL:
		case EROFS:
		case ENAMETOOLONG:
		case ESTALE:
		case kErrorBadHandle:
		case kErrorTooSmall:
			// These have the same value.
			return error;
		default:
			return EIO;
	}
}


static uint32_t
to_nfs_type(mode_t mode)
{
	switch (mode & S_IFMT) {
		case S_IFDIR:
			return 2;
		case S_IFBLK:
			return 3;
		case S_IFCHR:
			return 4;
		case S_IFLNK:
			return 5;
		case S_IFSOCK:
			return 6;
		case S_IFIFO:
			return 7;
		default:
			return 1;
	}
}


static void
write_time(XDRWriter& reply, const timespec& time)
{
	// NFS has unsigned seconds.
	int64_t seconds = std::max<int64_t>(0,
		std::min<int64_t>(time.tv_sec, UINT32_MAX));
	reply.UInt32(seconds);
	reply.UInt32(time.tv_nsec);
}


/*!	Writes an error followed by \a missing optional fields that are not there. */
static void
write_error(XDRWriter& reply, int error, int missing)
{
	reply.UInt32(to_nfs_error(error));
	for (int i = 0; i < missing; i++)
		reply.UInt32(0);
}


// #pragma mark -


NFSServer::NFSServer(Volume& volume, uid_t owner, gid_t group)
	:
	fVolume(volume),
	fOwner(owner),
	fGroup(group),
	fMounted(false),
	fConnections(0)
{
	char secret[kSecretSize];
	arc4random_buf(secret, sizeof(secret));
	fSecret.assign(secret, sizeof(secret));
	arc4random_buf(&fFileSystemID, sizeof(fFileSystemID));
}


void
NFSServer::Run(int listener)
{
	while (true) {
		int socket = accept(listener, NULL, NULL);
		if (socket < 0) {
			if (errno != EINTR && errno != ECONNABORTED)
				sleep(1);
			continue;
		}

		{
			std::lock_guard<std::mutex> locker(fLock);
			if (fConnections >= kMaxConnections) {
				close(socket);
				continue;
			}
			fConnections++;
		}

		int on = 1;
		setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
		setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));

		std::thread([this, socket]() {
			_Serve(socket);
			close(socket);
			std::lock_guard<std::mutex> locker(fLock);
			fConnections--;
		}).detach();
	}
}


void
NFSServer::_Serve(int socket)
{
	std::vector<uint8_t> record;
	while (ReadRecord(socket, kMaxCallSize, record)) {
		XDRReader call(record.data(), record.size());
		XDRWriter reply;
		if (!_HandleCall(call, reply) || !WriteRecord(socket, reply.Data()))
			break;
	}
}


/*!	Returns false if this is not a call at all. */
bool
NFSServer::_HandleCall(XDRReader& call, XDRWriter& reply)
{
	uint32_t transaction = call.UInt32();
	uint32_t type = call.UInt32();
	uint32_t rpcVersion = call.UInt32();
	uint32_t program = call.UInt32();
	uint32_t version = call.UInt32();
	uint32_t procedure = call.UInt32();
	uint32_t flavor = call.UInt32();
	std::string credentials = call.Opaque(400);
	call.UInt32();
	call.Opaque(400);
		// the verifier
	if (!call.IsValid() || type != kCall)
		return false;

	reply.UInt32(transaction);
	reply.UInt32(kReply);

	if (rpcVersion != kRPCVersion) {
		reply.UInt32(kDenied);
		reply.UInt32(kRPCMismatch);
		reply.UInt32(kRPCVersion);
		reply.UInt32(kRPCVersion);
		return true;
	}

	if (procedure != 0) {
		XDRReader reader((const uint8_t*)credentials.data(),
			credentials.size());
		reader.UInt32();
			// stamp
		reader.Opaque(255);
			// machine name
		uint32_t user = reader.UInt32();
		if (flavor != kAuthSys || !reader.IsValid()
			|| (user != fOwner && user != 0)) {
			reply.UInt32(kDenied);
			reply.UInt32(kAuthError);
			reply.UInt32(kAuthTooWeak);
			return true;
		}
	}

	reply.UInt32(kAccepted);
	reply.UInt32(kAuthNone);
	reply.UInt32(0);
	size_t statusPosition = reply.Size();

	if (program != kNFSProgram && program != kMountProgram) {
		reply.UInt32(kProgramUnavailable);
		return true;
	}
	if (version != kProtocolVersion) {
		reply.UInt32(kProgramMismatch);
		reply.UInt32(kProtocolVersion);
		reply.UInt32(kProtocolVersion);
		return true;
	}

	reply.UInt32(kSuccess);
	if (procedure == 0)
		return true;

	bool known = program == kNFSProgram ? _HandleNFS(procedure, call, reply)
		: _HandleMount(procedure, call, reply);
	if (!known || !call.IsValid()) {
		reply.Truncate(statusPosition);
		reply.UInt32(known ? kGarbageArguments : kProcedureUnavailable);
	}
	return true;
}


bool
NFSServer::_HandleMount(uint32_t procedure, XDRReader& call, XDRWriter& reply)
{
	switch (procedure) {
		case 1:	// MNT
		{
			call.Opaque(1024);
				// The path does not matter, there is only one volume.
			if (!call.IsValid())
				return true;

			std::lock_guard<std::mutex> locker(fLock);
			if (fMounted) {
				reply.UInt32(EACCES);
				return true;
			}
			fMounted = true;

			reply.UInt32(0);
			reply.Opaque(_HandleFor(fVolume.RootID()));
			reply.UInt32(1);
			reply.UInt32(kAuthSys);
			return true;
		}

		case 2:	// DUMP
		case 5:	// EXPORT
			reply.UInt32(0);
				// an empty list
			return true;

		case 3:	// UMNT
		case 4:	// UMNTALL
			return true;

		default:
			return false;
	}
}


bool
NFSServer::_HandleNFS(uint32_t procedure, XDRReader& call, XDRWriter& reply)
{
	switch (procedure) {
		case 1:
			_GetAttributes(call, reply);
			return true;
		case 3:
			_Lookup(call, reply);
			return true;
		case 4:
			_Access(call, reply);
			return true;
		case 5:
			_ReadLink(call, reply);
			return true;
		case 6:
			_Read(call, reply);
			return true;
		case 16:
			_ReadDirectory(call, reply, false);
			return true;
		case 17:
			_ReadDirectory(call, reply, true);
			return true;
		case 18:
			_FSStat(call, reply);
			return true;
		case 19:
			_FSInfo(call, reply);
			return true;
		case 20:
			_PathConf(call, reply);
			return true;

		case 2:		// SETATTR
		case 7:		// WRITE
		case 8:		// CREATE
		case 9:		// MKDIR
		case 10:	// SYMLINK
		case 11:	// MKNOD
		case 12:	// REMOVE
		case 13:	// RMDIR
		case 21:	// COMMIT
			write_error(reply, EROFS, 2);
			return true;
		case 14:	// RENAME
			write_error(reply, EROFS, 4);
			return true;
		case 15:	// LINK
			write_error(reply, EROFS, 3);
			return true;

		default:
			return false;
	}
}


// #pragma mark -


void
NFSServer::_GetAttributes(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	NodeInfo info;
	int error = _ReadHandle(call, id);
	if (error == 0)
		error = fVolume.GetNode(id, info);
	if (error != 0) {
		write_error(reply, error, 0);
		return;
	}

	reply.UInt32(0);
	_WriteAttributes(reply, info);
}


void
NFSServer::_Lookup(XDRReader& call, XDRWriter& reply)
{
	uint64_t directory = 0;
	int error = _ReadHandle(call, directory);
	std::string name = call.Opaque(kMaxCallSize);

	uint64_t id = 0;
	if (error == 0 && name.size() > kMaxNameLength)
		error = ENAMETOOLONG;
	if (error == 0 && (name.empty() || name.find('\0') != std::string::npos))
		error = EINVAL;
	if (error == 0)
		error = fVolume.Lookup(directory, name.c_str(), id);
	if (error == ENOENT) {
		for (const std::string& form : OtherUnicodeForms(name)) {
			error = fVolume.Lookup(directory, form.c_str(), id);
			if (error != ENOENT)
				break;
		}
	}

	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	reply.UInt32(0);
	reply.Opaque(_HandleFor(id));
	_WriteOptionalAttributes(reply, id);
	_WriteOptionalAttributes(reply, directory);
}


void
NFSServer::_Access(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	NodeInfo info;
	int error = _ReadHandle(call, id);
	uint32_t requested = call.UInt32();
	if (error == 0)
		error = fVolume.GetNode(id, info);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	// Whoever mounts the volume owns all of it, whatever the user IDs of the
	// system it came from were.
	uint32_t allowed = kAccessRead;
	if (S_ISDIR(info.mode))
		allowed |= kAccessLookup;
	else if ((info.mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0)
		allowed |= kAccessExecute;

	reply.UInt32(0);
	reply.UInt32(1);
	_WriteAttributes(reply, info);
	reply.UInt32(requested & allowed);
}


void
NFSServer::_ReadLink(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	std::string target;
	int error = _ReadHandle(call, id);
	if (error == 0)
		error = fVolume.ReadLink(id, target);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	reply.UInt32(0);
	_WriteOptionalAttributes(reply, id);
	reply.Opaque(target);
}


void
NFSServer::_Read(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	NodeInfo info;
	int error = _ReadHandle(call, id);
	uint64_t position = call.UInt64();
	uint32_t count = std::min(call.UInt32(), kMaxReadSize);

	if (error == 0)
		error = fVolume.GetNode(id, info);
	if (error == 0 && !S_ISREG(info.mode))
		error = S_ISDIR(info.mode) ? EISDIR : EINVAL;
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	if (position >= info.size)
		count = 0;
	else
		count = std::min<uint64_t>(count, info.size - position);

	size_t start = reply.Size();
	reply.UInt32(0);
	reply.UInt32(1);
	_WriteAttributes(reply, info);
	size_t countPosition = reply.Size();
	reply.UInt32(0);
	reply.UInt32(0);
	reply.UInt32(0);

	size_t dataPosition = reply.Size();
	size_t length = count;
	if (count > 0) {
		uint8_t* buffer = reply.Grow((count + 3) / 4 * 4);
		error = fVolume.Read(id, position, buffer, length);
		if (error != 0) {
			reply.Truncate(start);
			write_error(reply, error, 1);
			return;
		}

		// The padding has to be zero.
		size_t padded = (length + 3) / 4 * 4;
		memset(buffer + length, 0, padded - length);
		reply.Truncate(dataPosition + padded);
	}

	reply.SetUInt32(countPosition, length);
	reply.SetUInt32(countPosition + 4, position + length >= info.size);
	reply.SetUInt32(countPosition + 8, length);
}


void
NFSServer::_ReadDirectory(XDRReader& call, XDRWriter& reply, bool plus)
{
	uint64_t directory = 0;
	int error = _ReadHandle(call, directory);
	uint64_t cookie = call.UInt64();
	call.UInt64();
		// The cookie verifier: the directories never change.
	if (plus)
		call.UInt32();
			// the size without attributes and handles
	uint32_t maxSize = std::min(call.UInt32(), kMaxReadSize);

	std::shared_ptr<Listing> listing;
	if (error == 0)
		error = _GetListing(directory, listing);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	size_t start = reply.Size();
	reply.UInt32(0);
	_WriteOptionalAttributes(reply, directory);
	reply.UInt64(0);

	// A cookie is the index of the entry after the one it came with.
	bool any = false;
	while (cookie < listing->size()) {
		const DirectoryEntry& entry = (*listing)[cookie];
		size_t entryPosition = reply.Size();
		reply.UInt32(1);
		reply.UInt64(entry.id);
		reply.Opaque(entry.name);
		reply.UInt64(cookie + 1);
		if (plus) {
			_WriteOptionalAttributes(reply, entry.id);
			reply.UInt32(1);
			reply.Opaque(_HandleFor(entry.id));
		}

		if (reply.Size() - start + 8 > maxSize) {
			reply.Truncate(entryPosition);
			break;
		}
		any = true;
		cookie++;
	}

	bool atEnd = cookie >= listing->size();
	if (!any && !atEnd) {
		reply.Truncate(start);
		write_error(reply, kErrorTooSmall, 1);
		return;
	}

	reply.UInt32(0);
	reply.UInt32(atEnd);
}


void
NFSServer::_FSStat(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	int error = _ReadHandle(call, id);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	const VolumeInfo& info = fVolume.Info();
	reply.UInt32(0);
	_WriteOptionalAttributes(reply, id);
	reply.UInt64(info.totalBlocks * info.blockSize);
	reply.UInt64(info.freeBlocks * info.blockSize);
	reply.UInt64(info.freeBlocks * info.blockSize);
	// BFS has no fixed number of inodes, each takes a block.
	reply.UInt64(info.totalBlocks);
	reply.UInt64(info.freeBlocks);
	reply.UInt64(info.freeBlocks);
	reply.UInt32(UINT32_MAX);
}


void
NFSServer::_FSInfo(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	int error = _ReadHandle(call, id);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	reply.UInt32(0);
	_WriteOptionalAttributes(reply, id);
	reply.UInt32(kMaxReadSize);
	reply.UInt32(kPreferredReadSize);
	reply.UInt32(4096);
	reply.UInt32(kMaxReadSize);
	reply.UInt32(kPreferredReadSize);
	reply.UInt32(4096);
	reply.UInt32(kDirectorySize);
	reply.UInt64(INT64_MAX);
	reply.UInt32(0);
	reply.UInt32(1000);
		// time stamps are in microseconds
	reply.UInt32(0x02 | 0x08);
		// symbolic links, and PATHCONF is the same for all files
}


void
NFSServer::_PathConf(XDRReader& call, XDRWriter& reply)
{
	uint64_t id = 0;
	int error = _ReadHandle(call, id);
	if (error != 0) {
		write_error(reply, error, 1);
		return;
	}

	reply.UInt32(0);
	_WriteOptionalAttributes(reply, id);
	reply.UInt32(1);
		// BFS has no hard links
	reply.UInt32(kMaxNameLength);
	reply.UInt32(1);
		// longer names are refused
	reply.UInt32(1);
		// only root may change the owner
	reply.UInt32(0);
		// case sensitive
	reply.UInt32(1);
		// case preserving
}


// #pragma mark -


std::string
NFSServer::_HandleFor(uint64_t id) const
{
	std::string handle = fSecret;
	handle.append((const char*)&id, sizeof(id));
	return handle;
}


int
NFSServer::_ReadHandle(XDRReader& call, uint64_t& _id)
{
	std::string handle = call.Opaque(kMaxHandleSize);
	if (handle.size() != kHandleSize
		|| timingsafe_bcmp(handle.data(), fSecret.data(), kSecretSize) != 0) {
		return kErrorBadHandle;
	}

	memcpy(&_id, handle.data() + kSecretSize, sizeof(_id));
	return 0;
}


void
NFSServer::_WriteAttributes(XDRWriter& reply, const NodeInfo& info) const
{
	reply.UInt32(to_nfs_type(info.mode));
	reply.UInt32(info.mode & 07777);
	reply.UInt32(info.links);
	reply.UInt32(fOwner);
	reply.UInt32(fGroup);
	reply.UInt64(info.size);
	reply.UInt64(info.allocated);
	reply.UInt64(0);
		// device number
	reply.UInt64(fFileSystemID);
	reply.UInt64(info.id);
	write_time(reply, info.accessTime);
	write_time(reply, info.modificationTime);
	write_time(reply, info.changeTime);
}


void
NFSServer::_WriteOptionalAttributes(XDRWriter& reply, uint64_t id)
{
	NodeInfo info;
	if (fVolume.GetNode(id, info) != 0) {
		reply.UInt32(0);
		return;
	}

	reply.UInt32(1);
	_WriteAttributes(reply, info);
}


/*!	Large directories are read with many requests, so keep some listings. They
	cannot become outdated.
*/
int
NFSServer::_GetListing(uint64_t id, std::shared_ptr<Listing>& _listing)
{
	{
		std::lock_guard<std::mutex> locker(fLock);
		auto found = fListings.find(id);
		if (found != fListings.end()) {
			_listing = found->second;
			return 0;
		}
	}

	std::shared_ptr<Listing> listing = std::make_shared<Listing>();
	int error = fVolume.ReadDirectory(id, *listing);
	if (error != 0)
		return error;

	std::lock_guard<std::mutex> locker(fLock);
	if (fListings.size() >= kMaxListings)
		fListings.clear();
	fListings[id] = listing;
	_listing = listing;
	return 0;
}
