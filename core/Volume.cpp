/*
 * Copyright 2026, the bfs-macos authors.
 * Copyright 2009, Raghuram Nagireddy <raghuram87@gmail.com>.
 * SPDX-License-Identifier: MIT
 *
 * init_kernel() follows the one in src/tools/fs_shell/fuse.cpp of Haiku.
 */

#include <bfscore/Volume.h>

#include <errno.h>
#include <string.h>

#include <algorithm>
#include <mutex>

#include "DeviceHost.h"

#include "driver_settings.h"
#include "fd.h"
#include "fssh_dirent.h"
#include "fssh_errno.h"
#include "fssh_errors.h"
#include "fssh_fcntl.h"
#include "fssh_fs_info.h"
#include "fssh_fs_interface.h"
#include "fssh_fs_volume.h"
#include "fssh_module.h"
#include "fssh_stat.h"
#include "module.h"
#include "syscalls.h"
#include "vfs.h"


extern fssh_module_info* modules[];
extern fssh_module_info* bfs_big_endian_modules[];
	// The same code, built for the other byte order. See the Makefile.
extern fssh_file_system_module_info gRootFileSystem;


namespace bfscore {


using namespace FSShell;


typedef std::lock_guard<std::recursive_mutex> CoreLocker;

static std::recursive_mutex sCoreLock;
static uint32_t sNextMountPoint = 0;

static const size_t kDirectoryBufferSize = 16384;
static const size_t kMaxLinkLength = 65536;


static int
to_errno(fssh_status_t status)
{
	if (status >= FSSH_B_OK)
		return 0;
	int error = fssh_to_host_error(status);
	return error > 0 ? error : EIO;
}


static fssh_status_t
init_kernel()
{
	static bool sInitialized = false;
	if (sInitialized)
		return FSSH_B_OK;

	fssh_status_t error = module_init(NULL);
	if (error == FSSH_B_OK)
		error = driver_settings_init();
	if (error != FSSH_B_OK)
		return error;

	register_builtin_module(&gRootFileSystem.info);
	for (int i = 0; modules[i] != NULL; i++)
		register_builtin_module(modules[i]);
	for (int i = 0; bfs_big_endian_modules[i] != NULL; i++)
		register_builtin_module(bfs_big_endian_modules[i]);

	error = vfs_init(NULL);
	if (error != FSSH_B_OK)
		return error;

	gKernelIOContext = (io_context*)vfs_new_io_context(NULL);
	if (gKernelIOContext == NULL)
		return FSSH_B_NO_MEMORY;

	fssh_dev_t rootDevice = _kern_mount("/", NULL, "rootfs", 0, NULL, 0);
	if (rootDevice < 0)
		return rootDevice;

	error = _kern_setcwd(-1, "/");
	if (error == FSSH_B_OK)
		sInitialized = true;
	return error;
}


/*!	Holds a reference to a node of a volume. */
class NodeRef {
public:
	NodeRef(fssh_dev_t mount, uint64_t id)
		:
		fNode(NULL),
		fVolume(NULL)
	{
		void* node;
		fStatus = vfs_get_vnode(mount, id, &node);
		if (fStatus == FSSH_B_OK) {
			// struct vnode, which is private to vfs.cpp, starts with this.
			fNode = (fssh_fs_vnode*)node;
			fVolume = fssh_volume_for_vnode(fNode);
		}
	}

	~NodeRef()
	{
		if (fNode != NULL)
			vfs_put_vnode(fNode);
	}

	fssh_status_t		Status() const { return fStatus; }
	fssh_fs_volume*		Volume() const { return fVolume; }
	fssh_fs_vnode*		Node() const { return fNode; }
	fssh_fs_vnode_ops*	Ops() const { return fNode->ops; }

	fssh_status_t ReadStat(struct fssh_stat& _stat) const
	{
		memset(&_stat, 0, sizeof(_stat));
		return Ops()->read_stat(fVolume, fNode, &_stat);
	}

private:
	fssh_status_t		fStatus;
	fssh_fs_vnode*		fNode;
	fssh_fs_volume*		fVolume;
};


static timespec
to_timespec(const fssh_timespec& time)
{
	timespec result;
	result.tv_sec = time.tv_sec;
	result.tv_nsec = time.tv_nsec;
	return result;
}


// #pragma mark -


Volume::Volume()
	:
	fFileSystem(NULL),
	fMountID(-1),
	fRootID(0),
	fInfo()
{
}


Volume::~Volume()
{
	CoreLocker locker(sCoreLock);
	_Unmount();
	RemoveDevice(fDeviceName);
}


int
Volume::Mount(std::shared_ptr<BlockDevice> device,
	std::unique_ptr<Volume>& _volume)
{
	CoreLocker locker(sCoreLock);

	FoundVolume superBlock;
	if (!ReadSuperBlock(*device, superBlock))
		return EINVAL;

	int error = to_errno(init_kernel());
	if (error != 0)
		return error;

	std::unique_ptr<Volume> volume(new Volume);
	volume->fDeviceName = AddDevice(device);
	volume->fFileSystem = ((fssh_file_system_module_info*)(superBlock.bigEndian
		? bfs_big_endian_modules : modules)[0])->short_name;

	if (superBlock.dirty) {
		// BFS does not replay the journal of a volume it mounts read-only.
		// So let it mount and unmount read/write first; what it writes stays
		// in memory. It cannot write to volumes of the other byte order, whose
		// journal then remains as it is.
		error = volume->_Mount(0);
		if (error == 0)
			error = volume->_Unmount();
		if (error != 0)
			return error;

		if (!ReadSuperBlock(*DeviceWithChanges(volume->fDeviceName),
				superBlock)) {
			return EIO;
		}
		volume->fInfo.journalReplayed = !superBlock.dirty;
		volume->fInfo.journalDamaged = superBlock.dirty;
	}

	error = volume->_Mount(FSSH_B_MOUNT_READ_ONLY);
	if (error != 0)
		return error;

	struct fssh_fs_info info;
	error = to_errno(_kern_read_fs_info(volume->fMountID, &info));
	if (error != 0)
		return error;

	volume->fRootID = info.root;
	volume->fInfo.name.assign(info.volume_name,
		strnlen(info.volume_name, sizeof(info.volume_name)));
	volume->fInfo.blockSize = info.block_size;
	volume->fInfo.totalBlocks = info.total_blocks;
	volume->fInfo.freeBlocks = info.free_blocks;

	_volume = std::move(volume);
	return 0;
}


int
Volume::_Mount(uint32_t flags)
{
	if (fMountPoint.empty()) {
		std::string path = "/volume-" + std::to_string(sNextMountPoint++);
		fssh_status_t status = _kern_create_dir(-1, path.c_str(), 0755);
		if (status != FSSH_B_OK)
			return to_errno(status);
		fMountPoint = path;
	}

	fssh_dev_t id = _kern_mount(fMountPoint.c_str(), fDeviceName.c_str(),
		fFileSystem, flags, NULL, 0);
	if (id < 0)
		return to_errno(id);

	fMountID = id;
	return 0;
}


int
Volume::_Unmount()
{
	if (fMountID < 0)
		return 0;

	fssh_status_t status = _kern_unmount(fMountPoint.c_str(), 0);
	if (status == FSSH_B_OK)
		fMountID = -1;
	return to_errno(status);
}


int
Volume::GetNode(uint64_t id, NodeInfo& _info)
{
	CoreLocker locker(sCoreLock);

	NodeRef node(fMountID, id);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	struct fssh_stat st;
	fssh_status_t status = node.ReadStat(st);
	if (status != FSSH_B_OK)
		return to_errno(status);

	// The values of the standard type and permission bits are the same.
	_info.id = id;
	_info.mode = st.fssh_st_mode & (FSSH_S_IFMT | FSSH_S_IUMSK);
	_info.links = st.fssh_st_nlink;
	_info.uid = st.fssh_st_uid;
	_info.gid = st.fssh_st_gid;
	_info.size = st.fssh_st_size;
	_info.allocated = (uint64_t)st.fssh_st_blocks * 512;
	_info.accessTime = to_timespec(st.fssh_st_atim);
	_info.modificationTime = to_timespec(st.fssh_st_mtim);
	_info.changeTime = to_timespec(st.fssh_st_ctim);
	_info.creationTime = to_timespec(st.fssh_st_crtim);
	return 0;
}


int
Volume::Lookup(uint64_t directory, const char* name, uint64_t& _id)
{
	if (strcmp(name, ".") == 0
		|| (directory == fRootID && strcmp(name, "..") == 0)) {
		_id = directory;
		return 0;
	}

	CoreLocker locker(sCoreLock);

	NodeRef node(fMountID, directory);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	struct fssh_stat st;
	fssh_status_t status = node.ReadStat(st);
	if (status != FSSH_B_OK)
		return to_errno(status);
	if (!FSSH_S_ISDIR(st.fssh_st_mode))
		return ENOTDIR;

	fssh_vnode_id id;
	status = node.Ops()->lookup(node.Volume(), node.Node(), name, &id);
	if (status != FSSH_B_OK)
		return to_errno(status);

	// lookup() has acquired a reference to what it found.
	void* found;
	if (vfs_lookup_vnode(fMountID, id, (struct vnode**)&found) == FSSH_B_OK)
		vfs_put_vnode(found);

	_id = id;
	return 0;
}


int
Volume::ReadDirectory(uint64_t directory, std::vector<DirectoryEntry>& _entries)
{
	CoreLocker locker(sCoreLock);
	_entries.clear();

	NodeRef node(fMountID, directory);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	fssh_fs_cookie cookie;
	fssh_status_t status = node.Ops()->open_dir(node.Volume(), node.Node(),
		&cookie);
	if (status != FSSH_B_OK)
		return to_errno(status);

	std::vector<uint64_t> buffer(kDirectoryBufferSize / sizeof(uint64_t));
	while (true) {
		uint32_t count = UINT32_MAX;
		struct fssh_dirent* entry = (struct fssh_dirent*)buffer.data();
		status = node.Ops()->read_dir(node.Volume(), node.Node(), cookie, entry,
			kDirectoryBufferSize, &count);
		if (status != FSSH_B_OK || count == 0)
			break;

		for (; count > 0; count--) {
			// A damaged volume could have names no other system expects.
			if (entry->d_name[0] != '\0'
				&& strchr(entry->d_name, '/') == NULL) {
				uint64_t id = entry->d_ino;
				if (directory == fRootID && strcmp(entry->d_name, "..") == 0)
					id = fRootID;
				_entries.push_back({entry->d_name, id});
			}
			entry = (struct fssh_dirent*)((uint8_t*)entry + entry->d_reclen);
		}
	}

	node.Ops()->close_dir(node.Volume(), node.Node(), cookie);
	node.Ops()->free_dir_cookie(node.Volume(), node.Node(), cookie);
	return to_errno(status);
}


int
Volume::Read(uint64_t id, uint64_t position, void* buffer, size_t& _length)
{
	if (position > INT64_MAX)
		return EINVAL;

	CoreLocker locker(sCoreLock);

	NodeRef node(fMountID, id);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	fssh_fs_cookie cookie;
	fssh_status_t status = node.Ops()->open(node.Volume(), node.Node(),
		FSSH_O_RDONLY, &cookie);
	if (status != FSSH_B_OK)
		return to_errno(status);

	fssh_size_t length = _length;
	status = node.Ops()->read(node.Volume(), node.Node(), cookie, position,
		buffer, &length);

	node.Ops()->close(node.Volume(), node.Node(), cookie);
	node.Ops()->free_cookie(node.Volume(), node.Node(), cookie);

	_length = status == FSSH_B_OK ? length : 0;
	return to_errno(status);
}


int
Volume::ReadLink(uint64_t id, std::string& _target)
{
	CoreLocker locker(sCoreLock);

	NodeRef node(fMountID, id);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	struct fssh_stat st;
	fssh_status_t status = node.ReadStat(st);
	if (status != FSSH_B_OK)
		return to_errno(status);
	if (!FSSH_S_ISLNK(st.fssh_st_mode))
		return EINVAL;

	std::vector<char> buffer(kMaxLinkLength);
	fssh_size_t length = buffer.size();
	status = node.Ops()->read_symlink(node.Volume(), node.Node(), buffer.data(),
		&length);
	if (status != FSSH_B_OK)
		return to_errno(status);

	// The length is the one of the link, even if it did not fit.
	if (length > buffer.size())
		return ENAMETOOLONG;

	_target.assign(buffer.data(), strnlen(buffer.data(), length));
	return 0;
}


int
Volume::ListAttributes(uint64_t id, std::vector<AttributeInfo>& _attributes)
{
	CoreLocker locker(sCoreLock);
	_attributes.clear();

	NodeRef node(fMountID, id);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	fssh_fs_cookie cookie;
	fssh_status_t status = node.Ops()->open_attr_dir(node.Volume(), node.Node(),
		&cookie);
	if (status != FSSH_B_OK)
		return to_errno(status);

	std::vector<uint64_t> buffer(kDirectoryBufferSize / sizeof(uint64_t));
	while (true) {
		uint32_t count = 1;
		struct fssh_dirent* entry = (struct fssh_dirent*)buffer.data();
		status = node.Ops()->read_attr_dir(node.Volume(), node.Node(), cookie,
			entry, kDirectoryBufferSize, &count);
		if (status != FSSH_B_OK || count == 0)
			break;

		fssh_fs_cookie attribute;
		status = node.Ops()->open_attr(node.Volume(), node.Node(),
			entry->d_name, FSSH_O_RDONLY, &attribute);
		if (status != FSSH_B_OK)
			break;

		struct fssh_stat st;
		memset(&st, 0, sizeof(st));
		status = node.Ops()->read_attr_stat(node.Volume(), node.Node(),
			attribute, &st);
		node.Ops()->close_attr(node.Volume(), node.Node(), attribute);
		node.Ops()->free_attr_cookie(node.Volume(), node.Node(), attribute);
		if (status != FSSH_B_OK)
			break;

		_attributes.push_back({entry->d_name, st.fssh_st_type,
			(uint64_t)st.fssh_st_size});
	}

	node.Ops()->close_attr_dir(node.Volume(), node.Node(), cookie);
	node.Ops()->free_attr_dir_cookie(node.Volume(), node.Node(), cookie);
	return to_errno(status);
}


int
Volume::ReadAttribute(uint64_t id, const char* name, uint64_t position,
	void* buffer, size_t& _length)
{
	if (position > INT64_MAX)
		return EINVAL;

	CoreLocker locker(sCoreLock);

	NodeRef node(fMountID, id);
	if (node.Status() != FSSH_B_OK)
		return to_errno(node.Status());

	fssh_fs_cookie cookie;
	fssh_status_t status = node.Ops()->open_attr(node.Volume(), node.Node(),
		name, FSSH_O_RDONLY, &cookie);
	if (status == FSSH_B_ENTRY_NOT_FOUND)
		return ENOATTR;
	if (status != FSSH_B_OK)
		return to_errno(status);

	// BFS does not get reading beyond the end right for attributes in the inode
	// of a big endian volume.
	struct fssh_stat st;
	memset(&st, 0, sizeof(st));
	status = node.Ops()->read_attr_stat(node.Volume(), node.Node(), cookie,
		&st);
	fssh_size_t length = 0;
	if (status == FSSH_B_OK && position < (uint64_t)st.fssh_st_size) {
		length = std::min<uint64_t>(_length, st.fssh_st_size - position);
		status = node.Ops()->read_attr(node.Volume(), node.Node(), cookie,
			position, buffer, &length);
	}

	node.Ops()->close_attr(node.Volume(), node.Node(), cookie);
	node.Ops()->free_attr_cookie(node.Volume(), node.Node(), cookie);

	_length = status == FSSH_B_OK ? length : 0;
	return to_errno(status);
}


}	// namespace bfscore
