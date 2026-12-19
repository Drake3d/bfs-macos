/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef RPC_H
#define RPC_H


#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>


/*!	Decodes XDR (RFC 4506). Reading beyond the end gives zeros and is
	remembered, so that it only has to be checked once, with IsValid().
*/
class XDRReader {
public:
								XDRReader(const uint8_t* data, size_t size)
									: fData(data), fSize(size), fValid(true) {}

			bool				IsValid() const { return fValid; }

			uint32_t			UInt32();
			uint64_t			UInt64();
			std::string			Opaque(size_t maxLength);
			void				Skip(size_t length);

private:
			const uint8_t*		_Take(size_t length);

			const uint8_t*		fData;
			size_t				fSize;
			bool				fValid;
};


class XDRWriter {
public:
			void				UInt32(uint32_t value);
			void				UInt64(uint64_t value);
			void				Opaque(const void* data, size_t length);
			void				Opaque(const std::string& data)
									{ Opaque(data.data(), data.size()); }

			size_t				Size() const { return fData.size(); }
			void				Truncate(size_t size) { fData.resize(size); }
			void				SetUInt32(size_t position, uint32_t value);
			uint8_t*			Grow(size_t length);
									// valid until the next write
			const std::vector<uint8_t>& Data() const { return fData; }

private:
			std::vector<uint8_t> fData;
};


/*!	Reads a record from a TCP connection (RFC 5531, section 11). Returns false
	at the end of the connection, or if the record is too large.
*/
bool ReadRecord(int socket, size_t maxSize, std::vector<uint8_t>& _record);
bool WriteRecord(int socket, const std::vector<uint8_t>& record);


#endif	// RPC_H
