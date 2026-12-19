/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include "RPC.h"

#include <arpa/inet.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/uio.h>


static const uint32_t kLastFragment = 0x80000000;


static size_t
padding(size_t length)
{
	return (4 - length % 4) % 4;
}


const uint8_t*
XDRReader::_Take(size_t length)
{
	if (!fValid || length > fSize) {
		fValid = false;
		return NULL;
	}

	const uint8_t* data = fData;
	fData += length;
	fSize -= length;
	return data;
}


uint32_t
XDRReader::UInt32()
{
	const uint8_t* data = _Take(4);
	if (data == NULL)
		return 0;

	uint32_t value;
	memcpy(&value, data, 4);
	return ntohl(value);
}


uint64_t
XDRReader::UInt64()
{
	uint64_t high = UInt32();
	return high << 32 | UInt32();
}


std::string
XDRReader::Opaque(size_t maxLength)
{
	uint32_t length = UInt32();
	if (length > maxLength) {
		fValid = false;
		return std::string();
	}

	const uint8_t* data = _Take(length);
	if (data == NULL || _Take(padding(length)) == NULL)
		return std::string();
	return std::string((const char*)data, length);
}


void
XDRReader::Skip(size_t length)
{
	_Take(length);
}


// #pragma mark -


void
XDRWriter::UInt32(uint32_t value)
{
	value = htonl(value);
	memcpy(Grow(4), &value, 4);
}


void
XDRWriter::UInt64(uint64_t value)
{
	UInt32(value >> 32);
	UInt32((uint32_t)value);
}


void
XDRWriter::Opaque(const void* data, size_t length)
{
	UInt32(length);
	uint8_t* target = Grow(length + padding(length));
	if (length > 0)
		memcpy(target, data, length);
}


void
XDRWriter::SetUInt32(size_t position, uint32_t value)
{
	value = htonl(value);
	memcpy(fData.data() + position, &value, 4);
}


uint8_t*
XDRWriter::Grow(size_t length)
{
	size_t position = fData.size();
	fData.resize(position + length);
	return fData.data() + position;
}


// #pragma mark -


static bool
receive_all(int socket, void* buffer, size_t length)
{
	uint8_t* target = (uint8_t*)buffer;
	while (length > 0) {
		ssize_t received = recv(socket, target, length, 0);
		if (received < 0 && errno == EINTR)
			continue;
		if (received <= 0)
			return false;
		target += received;
		length -= received;
	}
	return true;
}


bool
ReadRecord(int socket, size_t maxSize, std::vector<uint8_t>& _record)
{
	_record.clear();
	uint32_t header;
	do {
		if (!receive_all(socket, &header, sizeof(header)))
			return false;
		header = ntohl(header);

		size_t length = header & ~kLastFragment;
		size_t position = _record.size();
		if (length > maxSize - position
			|| (length == 0 && (header & kLastFragment) == 0)) {
			return false;
		}
		_record.resize(position + length);
		if (!receive_all(socket, _record.data() + position, length))
			return false;
	} while ((header & kLastFragment) == 0);

	return true;
}


bool
WriteRecord(int socket, const std::vector<uint8_t>& record)
{
	uint32_t header = htonl(kLastFragment | (uint32_t)record.size());
	struct iovec vecs[2] = {
		{&header, sizeof(header)},
		{(void*)record.data(), record.size()}
	};
	struct msghdr message = {};
	message.msg_iov = vecs;
	message.msg_iovlen = 2;

	while (message.msg_iovlen > 0) {
		ssize_t sent = sendmsg(socket, &message, 0);
		if (sent < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}

		while (message.msg_iovlen > 0
			&& (size_t)sent >= message.msg_iov[0].iov_len) {
			sent -= message.msg_iov[0].iov_len;
			message.msg_iov++;
			message.msg_iovlen--;
		}
		if (message.msg_iovlen > 0) {
			message.msg_iov[0].iov_base
				= (uint8_t*)message.msg_iov[0].iov_base + sent;
			message.msg_iov[0].iov_len -= sent;
		}
	}
	return true;
}
