/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef NFS_SERVER_H
#define NFS_SERVER_H


#include <sys/types.h>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <bfscore/Volume.h>

#include "RPC.h"


/*!	Serves one volume read-only over NFS version 3 (RFC 1813), and the MOUNT
	protocol on the same port. Made for the NFS client of the same machine.

	Other users of the machine can connect as well, so:
	- only requests of the owner and of root are answered,
	- the user ID in a request is merely a claim. File handles contain a
	  secret, and the handle of the root directory is given out only once, to
	  the mount this server was started for.
*/
class NFSServer {
public:
								NFSServer(bfscore::Volume& volume, uid_t owner,
									gid_t group);

			void				Run(int listener);
									// does not return

private:
			typedef std::vector<bfscore::DirectoryEntry> Listing;

			void				_Serve(int socket);
			bool				_HandleCall(XDRReader& call, XDRWriter& reply);
			bool				_HandleMount(uint32_t procedure,
									XDRReader& call, XDRWriter& reply);
			bool				_HandleNFS(uint32_t procedure, XDRReader& call,
									XDRWriter& reply);

			void				_GetAttributes(XDRReader& call,
									XDRWriter& reply);
			void				_Lookup(XDRReader& call, XDRWriter& reply);
			void				_Access(XDRReader& call, XDRWriter& reply);
			void				_ReadLink(XDRReader& call, XDRWriter& reply);
			void				_Read(XDRReader& call, XDRWriter& reply);
			void				_ReadDirectory(XDRReader& call,
									XDRWriter& reply, bool plus);
			void				_FSStat(XDRReader& call, XDRWriter& reply);
			void				_FSInfo(XDRReader& call, XDRWriter& reply);
			void				_PathConf(XDRReader& call, XDRWriter& reply);

			std::string			_HandleFor(uint64_t id) const;
			int					_ReadHandle(XDRReader& call, uint64_t& _id);
			void				_WriteAttributes(XDRWriter& reply,
									const bfscore::NodeInfo& info) const;
			void				_WriteOptionalAttributes(XDRWriter& reply,
									uint64_t id);
			int					_GetListing(uint64_t id,
									std::shared_ptr<Listing>& _listing);

			bfscore::Volume&	fVolume;
			uid_t				fOwner;
			gid_t				fGroup;
			std::string			fSecret;
			uint64_t			fFileSystemID;

			std::mutex			fLock;
			bool				fMounted;
			uint32_t			fConnections;
			std::map<uint64_t, std::shared_ptr<Listing>> fListings;
};


#endif	// NFS_SERVER_H
