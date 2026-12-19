/*
 * Copyright 2026, the bfs-macos authors.
 * SPDX-License-Identifier: MIT
 */
#ifndef DEVICE_HOST_H
#define DEVICE_HOST_H


#include <memory>
#include <string>

#include <bfscore/BlockDevice.h>


namespace bfscore {


/*!	Makes \a device available to the file system code under the returned
	name. What is written to it is kept in memory until it is removed.
*/
std::string	AddDevice(std::shared_ptr<BlockDevice> device);
void		RemoveDevice(const std::string& name);

/*!	Returns the device with what has been written to it applied. */
std::shared_ptr<BlockDevice> DeviceWithChanges(const std::string& name);


}	// namespace bfscore


#endif	// DEVICE_HOST_H
