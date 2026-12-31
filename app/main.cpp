/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <bfscore/Volume.h>

#include "Logs.h"
#include "NFSServer.h"


using namespace bfscore;


static const int kListenerFD = 3;
	// where the serving process expects its socket

static FILE* sOut;
	// The file system code prints to stdout, so that goes elsewhere.


static void
usage(FILE* out)
{
	fprintf(out,
		"Reads volumes of the Be File System (BeOS, Haiku, RenkuOS). Never\n"
		"writes to them.\n"
		"\n"
		"usage: bfs-macos list <device>\n"
		"       bfs-macos mount [-p <partition>] <device> [<directory>]\n"
		"       bfs-macos unmount <directory>\n"
		"       bfs-macos ls [-p <partition>] <device> [<path>]\n"
		"       bfs-macos cat [-p <partition>] <device> <path>\n"
		"       bfs-macos attrs [-p <partition>] <device> <path> [<name>]\n"
		"       bfs-macos logs [-p <partition>] [-a <path>]... <source>\n"
		"                      [<directory>]\n"
		"\n"
		"<device> is a disk image or a disk such as /dev/disk4s2. Without a\n"
		"<directory>, the volume is mounted in ~/BFS. attrs lists the\n"
		"attributes of a file, or writes the contents of one to the standard\n"
		"output.\n"
		"\n"
		"logs saves the system logs, crash reports, kernel settings, and the\n"
		"list of packages, and what is added with -a, to a new folder on the\n"
		"desktop or in <directory>. <source> is a mounted volume, such as\n"
		"~/BFS/RenkuOS, or a <device>.\n");
}


__attribute__((noreturn, format(printf, 1, 2))) static void
fail(const char* format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	fprintf(stderr, "bfs-macos: ");
	vfprintf(stderr, format, arguments);
	fprintf(stderr, "\n");
	va_end(arguments);
	exit(1);
}


/*!	Moves our own output away from stdout, and stdout to nowhere. */
static void
separate_output()
{
	int fd = dup(STDOUT_FILENO);
	if (fd < 0 || (sOut = fdopen(fd, "w")) == NULL)
		fail("cannot set up the output: %s", strerror(errno));
	fcntl(fd, F_SETFD, FD_CLOEXEC);

	if (getenv("BFS_MACOS_DEBUG") != NULL) {
		dup2(STDERR_FILENO, STDOUT_FILENO);
		return;
	}
	int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
	if (null >= 0) {
		dup2(null, STDOUT_FILENO);
		close(null);
	}
}


static void
finish_output()
{
	if (fflush(sOut) != 0 || ferror(sOut))
		fail("cannot write the output: %s", strerror(errno));
}


/*!	Names from the volume are not to be trusted with a terminal. */
static std::string
printable(const std::string& string)
{
	std::string result = string;
	for (char& c : result) {
		if ((unsigned char)c < 0x20 || c == 0x7f)
			c = '?';
	}
	return result;
}


static std::shared_ptr<BlockDevice>
open_device(const char* path, std::vector<FoundVolume>& _volumes)
{
	std::shared_ptr<BlockDevice> device;
	int error = OpenImage(path, device);
	if (error == 0)
		error = FindVolumes(*device, _volumes);
	if (error != 0)
		fail("cannot read \"%s\": %s", path, strerror(error));
	if (_volumes.empty())
		fail("there is no BFS volume on \"%s\"", path);
	return device;
}


static std::unique_ptr<Volume>
open_volume(const char* path, int partition, uint32_t& _partition)
{
	std::vector<FoundVolume> volumes;
	std::shared_ptr<BlockDevice> device = open_device(path, volumes);

	const FoundVolume* found = NULL;
	for (const FoundVolume& volume : volumes) {
		if (partition < 0 || volume.partition == (uint32_t)partition) {
			found = &volume;
			break;
		}
	}
	if (found == NULL)
		fail("there is no BFS volume on partition %d of \"%s\"", partition, path);
	if (partition < 0 && volumes.size() > 1) {
		fail("\"%s\" has several BFS volumes, choose one with -p (see "
			"\"bfs-macos list\")", path);
	}

	std::unique_ptr<Volume> volume;
	int error = Volume::Mount(std::make_shared<SubDevice>(device, found->offset,
		found->size), volume);
	if (error != 0)
		fail("cannot open the volume \"%s\": %s",
			printable(found->name).c_str(), strerror(error));

	if (volume->Info().journalDamaged) {
		fprintf(stderr, "bfs-macos: warning: the journal of this volume could "
			"not be replayed, some files may be wrong or missing\n");
	}
	_partition = found->partition;
	return volume;
}


static uint64_t
find_path(Volume& volume, const char* path)
{
	uint64_t id = volume.RootID();
	std::string rest = path;
	size_t position = 0;
	while (position < rest.size()) {
		size_t end = std::min(rest.find('/', position), rest.size());
		if (end > position) {
			int error = volume.Lookup(id,
				rest.substr(position, end - position).c_str(), id);
			if (error != 0)
				fail("%s: %s", path, strerror(error));
		}
		position = end + 1;
	}
	return id;
}


// #pragma mark - reading without mounting


static int
command_list(const char* path)
{
	std::vector<FoundVolume> volumes;
	open_device(path, volumes);

	fprintf(sOut, "%9s  %14s  %10s  %-6s  %-5s  %s\n", "PARTITION", "SIZE",
		"BLOCK SIZE", "ENDIAN", "STATE", "NAME");
	for (const FoundVolume& volume : volumes) {
		std::string partition = volume.partition == 0 ? "-"
			: std::to_string(volume.partition);
		fprintf(sOut, "%9s  %14" PRIu64 "  %10" PRIu32 "  %-6s  %-5s  %s\n",
			partition.c_str(), volume.fsSize, volume.blockSize,
			volume.bigEndian ? "big" : "little", volume.dirty ? "dirty" : "clean", printable(volume.name).c_str());
	}
	finish_output();
	return 0;
}


static int
command_ls(Volume& volume, const char* path)
{
	uint64_t id = find_path(volume, path);
	std::vector<DirectoryEntry> entries;
	int error = volume.ReadDirectory(id, entries);
	if (error == ENOTDIR)
		entries.push_back({path, id});
	else if (error != 0)
		fail("%s: %s", path, strerror(error));

	int result = 0;
	for (const DirectoryEntry& entry : entries) {
		if (entry.name == "." || entry.name == "..")
			continue;

		NodeInfo info;
		error = volume.GetNode(entry.id, info);
		if (error != 0) {
			fprintf(stderr, "bfs-macos: %s: %s\n",
				printable(entry.name).c_str(), strerror(error));
			result = 1;
			continue;
		}

		char mode[12];
		strmode(info.mode, mode);
		char date[32];
		struct tm time;
		localtime_r(&info.modificationTime.tv_sec, &time);
		strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &time);
		fprintf(sOut, "%s %12" PRIu64 "  %s  %s", mode, info.size, date,
			printable(entry.name).c_str());

		std::string target;
		if (S_ISLNK(info.mode) && volume.ReadLink(entry.id, target) == 0)
			fprintf(sOut, " -> %s", printable(target).c_str());
		fprintf(sOut, "\n");
	}
	finish_output();
	return result;
}


static int
command_cat(Volume& volume, const char* path)
{
	uint64_t id = find_path(volume, path);
	std::vector<uint8_t> buffer(1024 * 1024);
	uint64_t position = 0;
	while (true) {
		size_t length = buffer.size();
		int error = volume.Read(id, position, buffer.data(), length);
		if (error != 0)
			fail("%s: %s", path, strerror(error));
		if (length == 0)
			break;
		if (fwrite(buffer.data(), 1, length, sOut) != length)
			break;
		position += length;
	}
	finish_output();
	return 0;
}


static int
command_attrs(Volume& volume, const char* path, const char* name)
{
	uint64_t id = find_path(volume, path);
	if (name != NULL) {
		std::vector<uint8_t> buffer(65536);
		uint64_t position = 0;
		while (true) {
			size_t length = buffer.size();
			int error = volume.ReadAttribute(id, name, position, buffer.data(),
				length);
			if (error != 0)
				fail("%s: %s: %s", path, name, strerror(error));
			if (length == 0)
				break;
			if (fwrite(buffer.data(), 1, length, sOut) != length)
				break;
			position += length;
		}
		finish_output();
		return 0;
	}

	std::vector<AttributeInfo> attributes;
	int error = volume.ListAttributes(id, attributes);
	if (error != 0)
		fail("%s: %s", path, strerror(error));

	for (const AttributeInfo& attribute : attributes) {
		char type[16];
		bool isText = true;
		for (int i = 0; i < 4; i++) {
			type[i] = attribute.type >> (24 - 8 * i);
			if (type[i] < 0x20 || type[i] > 0x7e)
				isText = false;
		}
		type[4] = '\0';
		if (!isText)
			snprintf(type, sizeof(type), "0x%" PRIx32, attribute.type);
		fprintf(sOut, "%-10s %10" PRIu64 "  %s\n", type, attribute.size,
			printable(attribute.name).c_str());
	}
	finish_output();
	return 0;
}


// #pragma mark - mounting


static bool
is_mounted(const std::string& directory)
{
	int count = getfsstat(NULL, 0, MNT_NOWAIT);
	if (count < 0)
		return true;

	std::vector<struct statfs> mounts(count + 16);
	count = getfsstat(mounts.data(), mounts.size() * sizeof(struct statfs),
		MNT_NOWAIT);
	if (count < 0)
		return true;

	for (int i = 0; i < count; i++) {
		if (directory == mounts[i].f_mntonname
			&& strcmp(mounts[i].f_fstypename, "nfs") == 0) {
			return true;
		}
	}
	return false;
}


/*!	Runs a program and returns whether it succeeded. */
static bool
run(std::vector<const char*> arguments, int errorFD)
{
	arguments.push_back(NULL);
	pid_t child = fork();
	if (child == 0) {
		if (errorFD >= 0)
			dup2(errorFD, STDERR_FILENO);
		execv(arguments[0], (char* const*)arguments.data());
		_exit(127);
	}
	if (child < 0)
		return false;

	int status;
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR)
			return false;
	}
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}


static std::string
executable_path()
{
	char path[PATH_MAX];
	uint32_t size = sizeof(path);
	char resolved[PATH_MAX];
	if (_NSGetExecutablePath(path, &size) != 0
		|| realpath(path, resolved) == NULL) {
		fail("cannot find my own program file");
	}
	return resolved;
}


static std::string
log_path()
{
	if (geteuid() == 0)
		return "/var/log/bfs-macos.log";
	struct passwd* user = getpwuid(getuid());
	return std::string(user != NULL ? user->pw_dir : "/tmp")
		+ "/Library/Logs/bfs-macos.log";
}


static int
open_listener(uint16_t& _port)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address = {};
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (listener < 0
		|| bind(listener, (struct sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 8) != 0
		|| getsockname(listener, (struct sockaddr*)&address, &length) != 0) {
		fail("cannot open a local socket: %s", strerror(errno));
	}
	fcntl(listener, F_SETFD, FD_CLOEXEC);
	_port = ntohs(address.sin_port);
	return listener;
}


/*!	The host name to mount from, which is what Finder shows as the server. Names
	below localhost are for this machine, but not every macOS resolves them.
*/
static std::string
server_name()
{
	static const char* const kName = "BFS.localhost";
	struct addrinfo hints = {};
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	struct addrinfo* addresses;
	if (getaddrinfo(kName, NULL, &hints, &addresses) != 0)
		return "localhost";

	bool isLocal = addresses != NULL;
	for (struct addrinfo* info = addresses; info != NULL; info = info->ai_next) {
		if (((struct sockaddr_in*)info->ai_addr)->sin_addr.s_addr
				!= htonl(INADDR_LOOPBACK)) {
			isLocal = false;
		}
	}
	freeaddrinfo(addresses);
	return isLocal ? kName : "localhost";
}


static std::string
safe_name(const std::string& name)
{
	std::string result;
	for (char c : name)
		result += (unsigned char)c < 0x20 || strchr("/:,\\\x7f", c) ? '_' : c;
	if (result.empty() || result[0] == '.')
		result = "BFS" + result;
	return result;
}


/*!	The process the NFS client talks to. Started anew rather than only forked,
	since it uses CoreFoundation and threads.
*/
static int
command_serve(char** arguments)
{
	const char* device = arguments[0];
	int partition = atoi(arguments[1]);
	uid_t owner = strtoul(arguments[2], NULL, 10);
	gid_t group = strtoul(arguments[3], NULL, 10);
	std::string directory = arguments[4];

	signal(SIGPIPE, SIG_IGN);

	uint32_t found;
	std::unique_ptr<Volume> volume = open_volume(device, partition, found);

	// Not to stay forever should the parent get killed.
	pid_t parent = getppid();
	std::thread([=]() {
		while (getppid() == parent || is_mounted(directory))
			sleep(2);
		_exit(0);
	}).detach();

	NFSServer server(*volume, owner, group);
	server.Run(kListenerFD);
	return 0;
}


static pid_t
start_server(const std::string& program, const std::string& device,
	uint32_t partition, uid_t owner, gid_t group, const std::string& directory,
	int listener)
{
	std::string partitionString = std::to_string(partition);
	std::string ownerString = std::to_string(owner);
	std::string groupString = std::to_string(group);
	std::string log = log_path();

	pid_t child = fork();
	if (child != 0)
		return child;

	int logFD = open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW,
		0600);
	if (logFD >= 0) {
		dup2(logFD, STDOUT_FILENO);
		dup2(logFD, STDERR_FILENO);
		if (logFD > kListenerFD)
			close(logFD);
	}
	if (listener == kListenerFD)
		fcntl(listener, F_SETFD, 0);
	else
		dup2(listener, kListenerFD);
	execl(program.c_str(), program.c_str(), "_serve", device.c_str(),
		partitionString.c_str(), ownerString.c_str(), groupString.c_str(),
		directory.c_str(), (char*)NULL);
	_exit(127);
}


static volatile sig_atomic_t sQuit = 0;


static void
handle_quit(int)
{
	sQuit = 1;
}


/*!	Stays in the background for as long as the volume is mounted, so that a
	server that crashes does not leave a dead mount behind.
*/
static void
supervise(const std::string& directory, pid_t server)
{
	while (is_mounted(directory)) {
		int status;
		if (waitpid(server, &status, WNOHANG) == server) {
			run({"/sbin/umount", "-f", directory.c_str()}, -1);
			return;
		}
		if (sQuit != 0) {
			sQuit = 0;
			run({"/sbin/umount", directory.c_str()}, -1);
				// Goes on if the volume is in use.
			continue;
		}
		sleep(1);
	}
	kill(server, SIGTERM);
	waitpid(server, NULL, 0);
}


static int
command_mount(const char* device, int partition, const char* directory)
{
	char devicePath[PATH_MAX];
	if (strncmp(device, "/dev/fd/", 8) == 0) {
		// An open descriptor: realpath() would put the name of its file there.
		strlcpy(devicePath, device, sizeof(devicePath));
	} else if (realpath(device, devicePath) == NULL)
		fail("cannot read \"%s\": %s", device, strerror(errno));

	// Find out about problems with the volume while there is someone to tell.
	uint32_t found;
	std::string name;
	{
		std::unique_ptr<Volume> volume = open_volume(devicePath, partition,
			found);
		name = safe_name(volume->Info().name);
		if (volume->Info().journalReplayed) {
			fprintf(sOut, "The volume was not unmounted cleanly. Its journal "
				"is replayed in memory only.\n");
		}
	}

	// With sudo, the files are for the user who called it.
	uid_t owner = getuid();
	gid_t group = getgid();
	const char* sudoUser = getenv("SUDO_UID");
	const char* sudoGroup = getenv("SUDO_GID");
	if (owner == 0 && sudoUser != NULL && sudoGroup != NULL) {
		owner = strtoul(sudoUser, NULL, 10);
		group = strtoul(sudoGroup, NULL, 10);
	}

	std::string target;
	bool created = false;
	if (directory != NULL) {
		target = directory;
	} else {
		struct passwd* user = getpwuid(owner);
		if (user == NULL)
			fail("cannot find your home directory, please name a directory");
		std::string parent = std::string(user->pw_dir) + "/BFS";
		if (mkdir(parent.c_str(), 0755) == 0)
			lchown(parent.c_str(), owner, group);
		target = parent + "/" + name;
		for (int i = 2; is_mounted(target); i++)
			target = parent + "/" + name + " " + std::to_string(i);
	}

	if (mkdir(target.c_str(), 0755) == 0) {
		created = true;
		lchown(target.c_str(), owner, group);
	} else if (errno != EEXIST)
		fail("cannot create \"%s\": %s", target.c_str(), strerror(errno));

	char targetPath[PATH_MAX];
	if (realpath(target.c_str(), targetPath) == NULL)
		fail("cannot use \"%s\": %s", target.c_str(), strerror(errno));
	if (is_mounted(targetPath))
		fail("something is already mounted at \"%s\"", targetPath);

	uint16_t port;
	int listener = open_listener(port);
	std::string program = executable_path();
	std::string host = server_name();

	int status[2];
	if (pipe(status) != 0)
		fail("cannot create a pipe: %s", strerror(errno));
	fcntl(status[0], F_SETFD, FD_CLOEXEC);
	fcntl(status[1], F_SETFD, FD_CLOEXEC);

	fflush(NULL);
	pid_t child = fork();
	if (child < 0)
		fail("cannot start a process: %s", strerror(errno));

	if (child == 0) {
		close(status[0]);
		setsid();
		chdir("/");
		int null = open("/dev/null", O_RDWR | O_CLOEXEC);
		for (int fd = 0; fd <= 2; fd++)
			dup2(null, fd);
		close(fileno(sOut));

		struct sigaction action = {};
		action.sa_handler = handle_quit;
		sigaction(SIGTERM, &action, NULL);
		sigaction(SIGINT, &action, NULL);
		sigaction(SIGHUP, &action, NULL);

		pid_t server = start_server(program, devicePath, found, owner, group,
			targetPath, listener);
		close(listener);

		// The volume cannot change, so there is no need to ask again for
		// attributes.
		std::string portString = std::to_string(port);
		std::string options = "vers=3,tcp,inet,port=" + portString
			+ ",mountport=" + portString + ",rdonly,nosuid,nodev,soft,intr"
			",locallocks,noquota,retrycnt=0,actimeo=3600,rsize=262144"
			",dsize=65536";
		std::string source = host + ":/" + name;

		bool mounted = server > 0 && run({"/sbin/mount_nfs", "-o",
			options.c_str(), source.c_str(), targetPath}, status[1]);
		if (mounted) {
			write(status[1], "", 1);
			close(status[1]);
			supervise(targetPath, server);
		} else {
			close(status[1]);
			if (server > 0) {
				kill(server, SIGTERM);
				waitpid(server, NULL, 0);
			}
		}

		if (created)
			rmdir(targetPath);
		_exit(0);
	}

	close(status[1]);
	close(listener);
	std::string message;
	char buffer[512];
	ssize_t length;
	while ((length = read(status[0], buffer, sizeof(buffer))) > 0
		|| (length < 0 && errno == EINTR)) {
		if (length > 0)
			message.append(buffer, length);
	}

	if (message.empty() || message.back() != '\0') {
		fail("cannot mount the volume: %s(see %s)", message.empty()
			? "the server did not start " : message.c_str(),
			log_path().c_str());
	}

	fprintf(sOut, "Mounted at %s\n", targetPath);
	finish_output();
	return 0;
}


// #pragma mark - logs


static int
command_logs(const char* source, int partition, const char* directory,
	const std::vector<std::string>& extra)
{
	namespace fs = std::filesystem;
	std::error_code error;

	// A volume that is not mounted is mounted for this.
	std::string root;
	std::string name;
	bool mounted = false;
	if (fs::is_directory(source, error)) {
		char path[PATH_MAX];
		if (realpath(source, path) == NULL)
			fail("cannot read \"%s\": %s", source, strerror(errno));
		root = path;
		name = fs::path(root).filename();
	} else {
		{
			uint32_t found;
			name = safe_name(open_volume(source, partition, found)->Info().name);
			partition = found;
		}
		char path[] = "/private/tmp/bfs-logs.XXXXXX";
		if (mkdtemp(path) == NULL)
			fail("cannot create a directory: %s", strerror(errno));
		root = path;
		std::string program = executable_path();
		std::string number = std::to_string(partition);
		if (!run({program.c_str(), "mount", "-p", number.c_str(), source,
				path}, -1)) {
			rmdir(path);
			return 1;
		}
		mounted = true;
	}

	uid_t owner = getuid();
	gid_t group = getgid();
	if (owner == 0 && getenv("SUDO_UID") != NULL
		&& getenv("SUDO_GID") != NULL) {
		owner = strtoul(getenv("SUDO_UID"), NULL, 10);
		group = strtoul(getenv("SUDO_GID"), NULL, 10);
	}

	std::string parent;
	struct passwd* user = getpwuid(owner);
	if (directory != NULL)
		parent = directory;
	else if (user != NULL)
		parent = std::string(user->pw_dir) + "/Desktop";

	char date[32];
	time_t now = time(NULL);
	struct tm local;
	localtime_r(&now, &local);
	strftime(date, sizeof(date), "%Y-%m-%d %H%M%S", &local);
	std::string target = parent + "/BFS logs " + safe_name(name) + " " + date;

	std::string problem;
	SavedLogs result;
	if (mkdir(target.c_str(), 0700) != 0)
		problem = "cannot create \"" + target + "\": " + strerror(errno);
	else {
		result = save_logs(root, target, extra);
		if (result.count == 0) {
			fs::remove_all(target, error);
			problem = "there are no logs on this volume";
		} else if (getuid() == 0) {
			lchown(target.c_str(), owner, group);
			for (const fs::directory_entry& entry
					: fs::recursive_directory_iterator(target, error)) {
				lchown(entry.path().c_str(), owner, group);
			}
		}
	}

	if (mounted) {
		run({"/sbin/umount", root.c_str()}, -1);
		rmdir(root.c_str());
	}

	for (const std::string& line : result.problems)
		fprintf(stderr, "bfs-macos: %s\n", printable(line).c_str());
	if (!problem.empty())
		fail("%s", problem.c_str());
	fprintf(sOut, "Saved %d files to %s\n", result.count, target.c_str());
	finish_output();
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		usage(stderr);
		return 1;
	}

	std::string command = argv[1];
	if (command == "-h" || command == "--help" || command == "help") {
		usage(stdout);
		return 0;
	}
	if (command == "_serve" && argc == 7)
		return command_serve(argv + 2);

	separate_output();

	int partition = -1;
	optind = 2;
	int option;
	std::vector<std::string> extra;
	while ((option = getopt(argc, argv, command == "logs" ? "p:a:" : "p:"))
			!= -1) {
		if (option == 'a') {
			extra.push_back(optarg);
			continue;
		}
		char* end;
		long value = option == 'p' ? strtol(optarg, &end, 10) : -1;
		if (value < 0 || value > INT_MAX || end == optarg || *end != '\0') {
			usage(stderr);
			return 1;
		}
		partition = value;
	}
	argc -= optind;
	argv += optind;

	if (command == "list" && argc == 1)
		return command_list(argv[0]);
	if (command == "mount" && (argc == 1 || argc == 2))
		return command_mount(argv[0], partition, argc == 2 ? argv[1] : NULL);
	if (command == "unmount" && argc == 1)
		return run({"/sbin/umount", argv[0]}, -1) ? 0 : 1;

	if (command == "logs" && (argc == 1 || argc == 2)) {
		return command_logs(argv[0], partition, argc == 2 ? argv[1] : NULL,
			extra);
	}

	uint32_t found;
	if (command == "ls" && (argc == 1 || argc == 2)) {
		return command_ls(*open_volume(argv[0], partition, found),
			argc == 2 ? argv[1] : "/");
	}
	if (command == "cat" && argc == 2)
		return command_cat(*open_volume(argv[0], partition, found), argv[1]);
	if (command == "attrs" && (argc == 2 || argc == 3)) {
		return command_attrs(*open_volume(argv[0], partition, found), argv[1],
			argc == 3 ? argv[2] : NULL);
	}

	usage(stderr);
	return 1;
}
