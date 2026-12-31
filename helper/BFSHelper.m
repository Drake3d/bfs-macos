// SPDX-License-Identifier: MIT
//
// Mounts disks with BFS, such as USB sticks, when they are connected. macOS
// itself only offers to initialize them.
//
// Only root may read disks, so this runs as a launch daemon. It does no more
// than look for the magic numbers of BFS, and open the disk. Everything else,
// above all the BFS code, is done by bfs-macos, which gets the open disk and
// runs as the user who is logged in.

#import <Foundation/Foundation.h>
#import <DiskArbitration/DiskArbitration.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <mach-o/dyld.h>
#include <pwd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>


// Where bfs-macos finds the disk. Its server needs 3 for itself.
static const int kDiskFD = 9;

static NSString* const kDriver
	= @"/Applications/BFS Mounter.app/Contents/MacOS/bfs-macos";


@interface Disk : NSObject
@property (copy) NSString* name;
@property BOOL started;
@property BOOL gone;
@property uid_t user;
@property (copy) NSString* directory;
@end

@implementation Disk
@end


// All of these are only used on the main queue.
static NSMutableDictionary<NSString*, Disk*>* sDisks;
static SCDynamicStoreRef sStore;
static BOOL sWithImages;
static BOOL sOpenFinder = YES;


// #pragma mark - running programs as the user


//! Becomes the user, and then the program. This is a process of its own, as
//! looking up the groups is not safe between fork() and exec().
static int
run_as_user(char** arguments)
{
	uid_t uid = (uid_t)strtoul(arguments[0], NULL, 10);
	struct passwd* user = getpwuid(uid);
	if (user == NULL || uid == 0)
		return 126;

	if (geteuid() == 0
		&& (initgroups(user->pw_name, user->pw_gid) != 0
			|| setgid(user->pw_gid) != 0 || setuid(uid) != 0)) {
		return 126;
	}
	if (getuid() != uid || geteuid() != uid)
		return 126;

	setenv("HOME", user->pw_dir, 1);
	setenv("USER", user->pw_name, 1);
	setenv("LOGNAME", user->pw_name, 1);
	setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
	if (chdir("/") != 0)
		return 126;

	execv(arguments[1], arguments + 1);
	fprintf(stderr, "cannot start %s: %s\n", arguments[1], strerror(errno));
	return 127;
}


//! Returns the exit status, and everything the program has written.
static int
run(NSArray<NSString*>* arguments, int diskFD, NSString** _output)
{
	int output[2];
	if (pipe(output) != 0)
		return -1;

	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
		O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, output[1], STDERR_FILENO);
	if (diskFD >= 0)
		posix_spawn_file_actions_adddup2(&actions, diskFD, kDiskFD);
	posix_spawnattr_t attributes;
	posix_spawnattr_init(&attributes);
	// Nothing else is inherited, and no signal is ignored or blocked, as they are
	// on the threads of dispatch queues: SIGTERM ends the server of bfs-macos.
	sigset_t signals;
	sigemptyset(&signals);
	posix_spawnattr_setsigmask(&attributes, &signals);
	sigfillset(&signals);
	posix_spawnattr_setsigdefault(&attributes, &signals);
	posix_spawnattr_setflags(&attributes,
		POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGDEF
			| POSIX_SPAWN_SETSIGMASK);

	char* argv[arguments.count + 1];
	for (NSUInteger i = 0; i < arguments.count; i++)
		argv[i] = (char*)arguments[i].UTF8String;
	argv[arguments.count] = NULL;
	char* environment[] = { "LANG=en_US.UTF-8", NULL };

	pid_t child;
	int error = posix_spawn(&child, argv[0], &actions, &attributes, argv,
		environment);
	posix_spawn_file_actions_destroy(&actions);
	posix_spawnattr_destroy(&attributes);
	close(output[1]);
	if (error != 0) {
		close(output[0]);
		return -1;
	}

	NSMutableData* data = [NSMutableData data];
	char buffer[1024];
	ssize_t length;
	while ((length = read(output[0], buffer, sizeof(buffer))) > 0
		|| (length < 0 && errno == EINTR)) {
		if (length > 0)
			[data appendBytes:buffer length:length];
	}
	close(output[0]);

	int status;
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (_output != NULL) {
		*_output = [[NSString alloc] initWithData:data
			encoding:NSUTF8StringEncoding] ?: @"";
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}


static NSString*
own_path(void)
{
	char path[PATH_MAX];
	uint32_t size = sizeof(path);
	return _NSGetExecutablePath(path, &size) == 0 ? @(path) : @"";
}


static NSArray<NSString*>*
as_user(uid_t user, NSArray<NSString*>* arguments)
{
	return [@[own_path(), @"_run", @(user).stringValue]
		arrayByAddingObjectsFromArray:arguments];
}


// #pragma mark - disks


static uint32_t
read32(const uint8_t* data, BOOL bigEndian)
{
	uint32_t value;
	memcpy(&value, data, sizeof(value));
	return bigEndian ? CFSwapInt32BigToHost(value)
		: CFSwapInt32LittleToHost(value);
}


static BOOL
is_super_block(const uint8_t* block)
{
	for (int bigEndian = 0; bigEndian < 2; bigEndian++) {
		if (read32(block + 32, bigEndian) == 0x42465331
			&& read32(block + 68, bigEndian) == 0xdd121031
			&& read32(block + 112, bigEndian) == 0x15b6830e) {
			return YES;
		}
	}
	return NO;
}


//! Opens the disk if it has BFS, otherwise returns -1.
static int
open_bfs(NSString* name)
{
	NSString* path = [@"/dev/" stringByAppendingString:name];
	int fd = open(path.UTF8String, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		NSLog(@"%@: cannot open it: %s", name, strerror(errno));
		return -1;
	}
	uint8_t blocks[4096];
	if (pread(fd, blocks, sizeof(blocks), 0) == sizeof(blocks)
		&& (is_super_block(blocks + 512) || is_super_block(blocks))) {
		return fd;
	}
	close(fd);
	return -1;
}


//! The name of a disk that could have BFS, or nil.
static NSString*
candidate(DADiskRef disk)
{
	NSDictionary* description = CFBridgingRelease(DADiskCopyDescription(disk));
	NSString* name = description[(id)kDADiskDescriptionMediaBSDNameKey];
	if (name == nil
		|| ![description[(id)kDADiskDescriptionMediaLeafKey] boolValue]
		|| [description[(id)kDADiskDescriptionDeviceInternalKey] boolValue]
		|| description[(id)kDADiskDescriptionVolumeKindKey] != nil) {
		return nil;
	}
	// Disk images are for BFS Mounter.
	NSString* protocol
		= description[(id)kDADiskDescriptionDeviceProtocolKey];
	if (!sWithImages && ([protocol isEqualToString:@"Virtual Interface"]
			|| [protocol isEqualToString:@"Disk Image"])) {
		return nil;
	}
	return name;
}


//! The installed driver: the one for everybody, or that of the user. It is only
//! run as the user, so it may be in a place that the user can change.
static NSString*
driver_for(uid_t user)
{
	if (access(kDriver.fileSystemRepresentation, X_OK) == 0)
		return kDriver;
	struct passwd* entry = getpwuid(user);
	return entry == NULL ? kDriver
		: [@(entry->pw_dir) stringByAppendingString:kDriver];
}


static uid_t
console_user(void)
{
	uid_t user = 0;
	NSString* name = CFBridgingRelease(
		SCDynamicStoreCopyConsoleUser(sStore, &user, NULL));
	if (name == nil || [name isEqualToString:@"loginwindow"])
		return 0;
	return user;
}


static void
unmount(Disk* disk, BOOL force)
{
	NSMutableArray* arguments = [NSMutableArray arrayWithObject:@"/sbin/umount"];
	if (force)
		[arguments addObject:@"-f"];
	[arguments addObject:disk.directory];
	run(as_user(disk.user, arguments), -1, NULL);
}


static void
mount_disk(Disk* disk)
{
	uid_t user = console_user();
	if (disk.started || user == 0)
		return;
			// Without a user, this is called again after the login.

	int fd = open_bfs(disk.name);
	if (fd < 0)
		return;
	disk.started = YES;
	disk.user = user;
	NSString* driver = driver_for(user);

	// A damaged volume could take forever, others should not have to wait.
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		NSString* output = @"";
		NSString* device = [NSString stringWithFormat:@"/dev/fd/%d", kDiskFD];
		int status = run(as_user(user, @[driver, @"mount", device]), fd,
			&output);
		close(fd);

		NSString* directory = nil;
		for (NSString* line in [output componentsSeparatedByString:@"\n"]) {
			if ([line hasPrefix:@"Mounted at "])
				directory = [line substringFromIndex:11];
			else if (line.length > 0)
				NSLog(@"%@: %@", disk.name, line);
		}
		if (status != 0 || directory == nil) {
			NSLog(@"%@: could not be mounted (%d)", disk.name, status);
			return;
		}
		NSLog(@"%@: mounted at %@", disk.name, directory);

		dispatch_async(dispatch_get_main_queue(), ^{
			disk.directory = directory;
			if (disk.gone) {
				unmount(disk, YES);
				return;
			}
			if (!sOpenFinder)
				return;
			NSArray* show = as_user(user, @[@"/usr/bin/open", directory]);
			if (geteuid() == 0) {
				// Finder is only reachable from the session of the user.
				show = [@[@"/bin/launchctl", @"asuser", @(user).stringValue]
					arrayByAddingObjectsFromArray:show];
			}
			if (run(show, -1, NULL) != 0)
				NSLog(@"%@: could not be shown in Finder", disk.name);
		});
	});
}


// #pragma mark - events


static DADissenterRef
release_claim(DADiskRef disk, void* context)
{
	// Whoever wants to have the disk, to erase it for example, may have it.
	return NULL;
}


//! Comes before macOS tries its own file systems. A disk that is claimed is
//! not reported as unreadable.
static void
disk_peek(DADiskRef disk, void* context)
{
	NSString* name = candidate(disk);
	if (name == nil)
		return;
	int fd = open_bfs(name);
	if (fd < 0)
		return;
	close(fd);
	NSLog(@"%@: has BFS", name);
	DADiskClaim(disk, kDADiskClaimOptionDefault, release_claim, NULL, NULL,
		NULL);
}


static void
disk_appeared(DADiskRef diskRef, void* context)
{
	NSString* name = candidate(diskRef);
	if (name == nil || sDisks[name] != nil)
		return;
	int fd = open_bfs(name);
	if (fd < 0)
		return;
	close(fd);

	Disk* disk = [[Disk alloc] init];
	disk.name = name;
	sDisks[name] = disk;
	mount_disk(disk);
}


static void
disk_disappeared(DADiskRef diskRef, void* context)
{
	const char* bsdName = DADiskGetBSDName(diskRef);
	Disk* disk = bsdName != NULL ? sDisks[@(bsdName)] : nil;
	if (disk == nil)
		return;
	NSLog(@"%@: was removed", disk.name);
	disk.gone = YES;
	[sDisks removeObjectForKey:disk.name];
	if (disk.directory != nil)
		unmount(disk, YES);
}


static void
user_changed(SCDynamicStoreRef store, CFArrayRef keys, void* context)
{
	for (Disk* disk in sDisks.allValues)
		mount_disk(disk);
}


int
main(int argc, char** argv)
{
	if (argc >= 4 && strcmp(argv[1], "_run") == 0)
		return run_as_user(argv + 2);

	@autoreleasepool {
		// for testing without being root
		for (int i = 1; i < argc; i++) {
			if (strcmp(argv[i], "--images") == 0)
				sWithImages = YES;
			else if (strcmp(argv[i], "--no-finder") == 0)
				sOpenFinder = NO;
			else {
				fprintf(stderr, "usage: %s [--images] [--no-finder]\n",
					argv[0]);
				return 1;
			}
		}

		sDisks = [NSMutableDictionary dictionary];
		sStore = SCDynamicStoreCreate(NULL, CFSTR("bfs-macos helper"),
			user_changed, NULL);
		DASessionRef session = DASessionCreate(NULL);
		if (sStore == NULL || session == NULL) {
			NSLog(@"cannot connect to the system");
			return 1;
		}

		NSString* key = CFBridgingRelease(
			SCDynamicStoreKeyCreateConsoleUser(NULL));
		SCDynamicStoreSetNotificationKeys(sStore,
			(__bridge CFArrayRef)@[key], NULL);
		SCDynamicStoreSetDispatchQueue(sStore, dispatch_get_main_queue());

		DARegisterDiskPeekCallback(session, NULL, 0, disk_peek, NULL);
		DARegisterDiskAppearedCallback(session, NULL, disk_appeared, NULL);
		DARegisterDiskDisappearedCallback(session, NULL, disk_disappeared,
			NULL);
		DASessionSetDispatchQueue(session, dispatch_get_main_queue());

		// Do not leave mounts behind that nobody looks after. Those in use
		// stay.
		signal(SIGTERM, SIG_IGN);
		dispatch_source_t quit = dispatch_source_create(
			DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0,
			dispatch_get_main_queue());
		dispatch_source_set_event_handler(quit, ^{
			for (Disk* disk in sDisks.allValues) {
				if (disk.directory != nil)
					unmount(disk, NO);
			}
			exit(0);
		});
		dispatch_resume(quit);

		dispatch_main();
	}
}
