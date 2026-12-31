/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include "Logs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>


namespace fs = std::filesystem;


static const uint64_t kMaxFileSize = 256 * 1024 * 1024;
static const int kMaxFiles = 5000;

// Not all of the settings: those of the network and the keystore have
// passwords in them.
static const char* const kPaths[] = {
	"system/var/log",						// Haiku, RenkuOS
	"var/log",								// BeOS
	"system/settings/kernel",
	"system/settings/packages",
	"home/config/settings/kernel",
};
static const char* const kReportDirectory = "home/Desktop";
static const char* const kPackageDirectory = "system/packages";


class Collector {
public:
	Collector(const fs::path& root, const fs::path& target)
		:
		fRoot(root),
		fTarget(target)
	{
	}

	SavedLogs& Result() { return fResult; }

	/*!	Whether the path exists, and does not leave the volume through a
		symbolic link.
	*/
	bool IsOnVolume(const fs::path& relative)
	{
		fs::path path = fRoot;
		for (const fs::path& part : relative) {
			if (part == ".." || part.is_absolute())
				return false;
			path /= part;
			struct stat st;
			if (lstat(path.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
				return false;
		}
		return true;
	}

	void Copy(const fs::path& relative)
	{
		if (!IsOnVolume(relative))
			return;
		std::error_code error;
		if (!fs::is_directory(fRoot / relative, error)) {
			_CopyFile(relative);
			return;
		}

		// This does not follow symbolic links.
		fs::recursive_directory_iterator iterator(fRoot / relative, error);
		while (!error && iterator != fs::recursive_directory_iterator()) {
			fs::path path = iterator->path();
			std::error_code statError;
			if (iterator->symlink_status(statError).type()
					== fs::file_type::regular) {
				_CopyFile(path.lexically_relative(fRoot));
			}
			iterator.increment(error);
		}
		if (error)
			_Problem(relative, error.message());
	}

	void CopyReports()
	{
		if (!IsOnVolume(kReportDirectory))
			return;
		std::error_code error;
		for (fs::directory_iterator iterator(fRoot / kReportDirectory, error);
				!error && iterator != fs::directory_iterator();
				iterator.increment(error)) {
			if (iterator->path().extension() == ".report")
				_CopyFile(iterator->path().lexically_relative(fRoot));
		}
		if (error)
			_Problem(kReportDirectory, error.message());
	}

	void ListPackages()
	{
		if (!IsOnVolume(kPackageDirectory))
			return;
		std::vector<std::string> names;
		std::error_code error;
		for (fs::directory_iterator iterator(fRoot / kPackageDirectory, error);
				!error && iterator != fs::directory_iterator();
				iterator.increment(error)) {
			if (iterator->path().extension() == ".hpkg")
				names.push_back(iterator->path().filename());
		}
		if (error)
			_Problem(kPackageDirectory, error.message());
		std::sort(names.begin(), names.end());

		FILE* file = fopen((fTarget / "packages.txt").c_str(), "wx");
		if (file == NULL) {
			_Problem("packages.txt", strerror(errno));
			return;
		}
		for (const std::string& name : names)
			fprintf(file, "%s\n", name.c_str());
		if (fclose(file) != 0)
			_Problem("packages.txt", strerror(errno));
	}

private:
	void _Problem(const fs::path& path, const std::string& problem)
	{
		fResult.problems.push_back(path.string() + ": " + problem);
	}

	void _CopyFile(const fs::path& relative)
	{
		int from = open((fRoot / relative).c_str(),
			O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		struct stat st;
		if (from < 0 || fstat(from, &st) != 0) {
			_Problem(relative, strerror(errno));
			if (from >= 0)
				close(from);
			return;
		}
		if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size > kMaxFileSize
			|| fResult.count >= kMaxFiles) {
			_Problem(relative, !S_ISREG(st.st_mode) ? "is not a file"
				: "left out, this is too much");
			close(from);
			return;
		}

		fs::path target = fTarget / relative;
		std::error_code error;
		fs::create_directories(target.parent_path(), error);
		int to = open(target.c_str(),
			O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (to < 0) {
			if (errno != EEXIST)
				_Problem(relative, strerror(errno));
			close(from);
			return;
		}

		std::vector<char> buffer(256 * 1024);
		ssize_t length;
		bool failed = false;
		while (!failed
			&& (length = read(from, buffer.data(), buffer.size())) != 0) {
			// What could be read of a damaged file stays.
			failed = length < 0 || write(to, buffer.data(), length) != length;
		}
		if (failed)
			_Problem(relative, strerror(errno));

		struct timespec times[2] = { st.st_atimespec, st.st_mtimespec };
		futimens(to, times);
		close(from);
		close(to);
		fResult.count++;
	}

private:
	fs::path	fRoot;
	fs::path	fTarget;
	SavedLogs	fResult;
};


SavedLogs
save_logs(const std::string& root, const std::string& target,
	const std::vector<std::string>& extra)
{
	Collector collector(root, target);
	for (const char* path : kPaths)
		collector.Copy(path);
	collector.CopyReports();
	for (const std::string& path : extra) {
		fs::path relative = fs::path(path).relative_path().lexically_normal();
		if (relative.empty() || relative == "."
			|| !collector.IsOnVolume(relative)) {
			collector.Result().problems.push_back(path + ": not found");
		} else
			collector.Copy(relative);
	}
	collector.ListPackages();
	return collector.Result();
}
