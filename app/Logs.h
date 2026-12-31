/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef BFS_MACOS_LOGS_H
#define BFS_MACOS_LOGS_H


#include <string>
#include <vector>


struct SavedLogs {
	int							count = 0;
	std::vector<std::string>	problems;
};


/*!	Copies what helps to find out about a failed installation from the mounted
	volume \a root to the existing directory \a target. \a extra are more paths
	on the volume.
*/
SavedLogs save_logs(const std::string& root, const std::string& target,
	const std::vector<std::string>& extra);


#endif	// BFS_MACOS_LOGS_H
