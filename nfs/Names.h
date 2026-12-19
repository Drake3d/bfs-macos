/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef NAMES_H
#define NAMES_H


#include <string>
#include <vector>


/*!	Returns the composed and decomposed Unicode forms of a file name that
	differ from it.

	BFS compares names byte by byte, and Haiku writes composed characters. Many
	macOS programs decompose the name they ask for.
*/
std::vector<std::string> OtherUnicodeForms(const std::string& name);


#endif	// NAMES_H
