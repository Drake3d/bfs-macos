/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */

#include "Names.h"

#include <CoreFoundation/CoreFoundation.h>

#include <algorithm>


static std::string
normalize(const std::string& name, CFStringNormalizationForm form)
{
	std::string result;
	CFStringRef original = CFStringCreateWithBytes(NULL,
		(const UInt8*)name.data(), name.size(), kCFStringEncodingUTF8, false);
	if (original == NULL)
		return result;

	CFMutableStringRef string = CFStringCreateMutableCopy(NULL, 0, original);
	CFRelease(original);
	if (string == NULL)
		return result;

	CFStringNormalize(string, form);

	char buffer[1024];
	if (CFStringGetCString(string, buffer, sizeof(buffer),
			kCFStringEncodingUTF8)) {
		result = buffer;
	}
	CFRelease(string);
	return result;
}


std::vector<std::string>
OtherUnicodeForms(const std::string& name)
{
	std::vector<std::string> forms;
	if (std::all_of(name.begin(), name.end(),
			[](unsigned char c) { return c < 0x80; })) {
		return forms;
	}

	for (CFStringNormalizationForm form
			: {kCFStringNormalizationFormC, kCFStringNormalizationFormD}) {
		std::string other = normalize(name, form);
		if (!other.empty() && other != name)
			forms.push_back(other);
	}
	return forms;
}
