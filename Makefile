# SPDX-License-Identifier: MIT
#
# The BFS code itself is not part of this repository: it is compiled from a
# RenkuOS (or Haiku) source tree. Set RENKU_SOURCE to it.

RENKU_SOURCE ?= $(abspath ../Source)
OUT := objects

CXX := clang++
OPT ?= -O2 -g
SANITIZE ?=
# What it is built for. "make dist" sets these, to build for other Macs too.
ARCH ?= $(shell uname -m)
MACOS_MIN ?= 13.0
TARGET := -arch $(ARCH) -mmacosx-version-min=$(MACOS_MIN)
COMMON := $(OPT) $(SANITIZE) $(TARGET) -MMD -MP

T := $(RENKU_SOURCE)
BFS := $(T)/src/add-ons/kernel/file_systems/bfs
SHARED := $(T)/src/add-ons/kernel/file_systems/shared
SHELL_DIR := $(T)/src/tools/fs_shell
LIBROOT := $(T)/src/build/libroot

# The flags these sources get from the RenkuOS build for the host tools.
TREE_DEFINES := -DARCH_$(ARCH) -D_NO_INLINE_ASM -D__NO_INLINE__ \
	-D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -D__STDC_FORMAT_MACROS \
	-D__STDC_LIMIT_MACROS -DHAIKU_HOST_USE_XATTR \
	-DHAIKU_HOST_PLATFORM_DARWIN -DHAIKU_HOST_PLATFORM_64_BIT \
	-DHAIKU_PACKAGING_ARCH=\"x86_64\"
TREE_INCLUDES := -iquote $(T)/build/config_headers \
	-I$(T)/headers/build -I$(T)/headers/build/os \
	-I$(T)/headers/build/os/kernel -I$(T)/headers/build/os/storage \
	-I$(T)/headers/build/os/support
FSSH_INCLUDES := -I$(T)/headers/private/shared \
	-I$(T)/headers/private/storage -I$(T)/headers/private/fs_shell \
	-I$(T)/headers/private/file_systems -I$(T)/headers/private \
	-I$(T)/headers/build/host/darwin
FS_FLAGS := $(COMMON) -std=c++11 -fno-rtti -Wall -Wno-multichar \
	-DFS_SHELL=1 -DHAIKU_BUILD_COMPATIBILITY_H -D__STRICT_ANSI__ \
	$(TREE_DEFINES) -iquote $(BFS) -iquote $(SHELL_DIR) $(TREE_INCLUDES) \
	$(FSSH_INCLUDES)
LIBROOT_FLAGS := $(COMMON) -std=c++11 -D_HAIKU_BUILD_DONT_REMAP_FD_FUNCTIONS=1 -include $(T)/headers/build/BeOSBuildCompatibility.h $(TREE_DEFINES) $(TREE_INCLUDES) \
	-I$(T)/headers/build/private/kernel -I$(T)/headers/build/private/system \
	-I$(T)/headers/build/host/darwin

CORE_FLAGS := $(COMMON) -std=c++17 -Wall -Wextra -Wno-unused-parameter \
	-Wno-multichar -DFS_SHELL=1 $(TREE_DEFINES) -Iinclude -iquote core -iquote $(SHELL_DIR) \
	-I$(T)/headers/private/fs_shell
APP_FLAGS := $(COMMON) -std=c++17 -Wall -Wextra -Iinclude -iquote nfs

BFS_SOURCES := bfs_disk_system BlockAllocator BPlusTree Attribute \
	CheckVisitor Debug FileSystemVisitor Index Inode Journal Query \
	ResizeVisitor Volume kernel_interface
SHARED_SOURCES := DeviceOpener QueryParserUtils
SHELL_SOURCES := atomic block_cache convertutf disk_device_manager \
	driver_settings errno fd file_cache kernel_export KPath hash list lock \
	module node_monitor path_util sem stdio string thread time vfs
LIBROOT_SOURCES := errors misc sem thread
CORE_SOURCES := BlockDevice DeviceHost PartitionScan QCow2Device Volume
APP_SOURCES := app/Logs app/main nfs/Names nfs/NFSServer nfs/RPC

TREE_OBJECTS := $(BFS_SOURCES:%=$(OUT)/bfs/%.o) \
	$(SHARED_SOURCES:%=$(OUT)/shared/%.o) \
	$(SHELL_SOURCES:%=$(OUT)/fs_shell/%.o) \
	$(OUT)/kernel/rootfs.o $(OUT)/kernel/file_map.o \
	$(LIBROOT_SOURCES:%=$(OUT)/libroot/%.o)
# BFS supports one byte order at a time. This is a second copy for volumes of
# BeOS for PowerPC, in which everything but its module list is made local, so
# that the two do not mix.
BIG_ENDIAN_OBJECTS := $(BFS_SOURCES:%=$(OUT)/bfs_big_endian/%.o)
CORE_OBJECTS := $(CORE_SOURCES:%=$(OUT)/core/%.o)
APP_OBJECTS := $(APP_SOURCES:%=$(OUT)/%.o)

all: $(OUT)/bfs-macos

$(OUT)/libbfscore.a: $(TREE_OBJECTS) $(OUT)/bfs_big_endian.o $(CORE_OBJECTS)
	rm -f $@
	ar rcs $@ $^

$(OUT)/bfs-macos: $(APP_OBJECTS) $(OUT)/libbfscore.a
	$(CXX) $(SANITIZE) $(TARGET) -g -o $@ $^ -lz -framework CoreFoundation

$(OUT)/bfs/%.o: $(BFS)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -c $< -o $@
$(OUT)/bfs_big_endian/%.o: $(BFS)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -DBFS_BIG_ENDIAN_ONLY -Dmodules=bfs_big_endian_modules \
		-c $< -o $@
$(OUT)/bfs_big_endian.o: $(BIG_ENDIAN_OBJECTS)
	ld -r -arch $(ARCH) -exported_symbol _bfs_big_endian_modules -o $@ $^
$(OUT)/shared/%.o: $(SHARED)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -c $< -o $@
$(OUT)/fs_shell/%.o: $(SHELL_DIR)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -c $< -o $@
$(OUT)/kernel/rootfs.o: $(T)/src/system/kernel/fs/rootfs.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -c $< -o $@
$(OUT)/kernel/file_map.o: $(T)/src/system/kernel/cache/file_map.cpp
	@mkdir -p $(@D)
	$(CXX) $(FS_FLAGS) -c $< -o $@
$(OUT)/libroot/%.o: $(LIBROOT)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(LIBROOT_FLAGS) -c $< -o $@
$(OUT)/libroot/errors.o: LIBROOT_FLAGS += -DBUILDING_HAIKU_ERROR_MAPPER=1
$(OUT)/core/%.o: core/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(CORE_FLAGS) -c $< -o $@
$(OUT)/app/%.o: app/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(APP_FLAGS) -c $< -o $@
$(OUT)/nfs/%.o: nfs/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(APP_FLAGS) -c $< -o $@

$(OUT)/walk: tests/walk.cpp $(OUT)/libbfscore.a
	$(CXX) $(APP_FLAGS) -o $@ $(filter %.cpp %.a,$^) -lz

# BFS Mounter.app: opens disk images from Finder
MOUNTER := $(OUT)/BFS Mounter.app
INSTALL_DIR ?= $(HOME)/Applications
LSREGISTER := /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister

app: $(OUT)/mounter.stamp

$(OUT)/BFSMounter: opener/BFSMounter.m
	clang $(OPT) -fobjc-arc -Wall $(TARGET) \
		-framework Cocoa -framework UniformTypeIdentifiers -o $@ $<

$(OUT)/mounter.stamp: $(OUT)/BFSMounter $(OUT)/bfs-macos opener/Info.plist installer/Help.html
	rm -rf "$(MOUNTER)"
	mkdir -p "$(MOUNTER)/Contents/MacOS" "$(MOUNTER)/Contents/Resources"
	cp installer/Help.html LICENSE "$(MOUNTER)/Contents/Resources/"
	cp opener/Info.plist "$(MOUNTER)/Contents/Info.plist"
	cp $(OUT)/BFSMounter $(OUT)/bfs-macos "$(MOUNTER)/Contents/MacOS/"
	codesign --force --sign - "$(MOUNTER)/Contents/MacOS/bfs-macos"
	codesign --force --sign - "$(MOUNTER)"
	touch $@

install-app: app
	mkdir -p "$(INSTALL_DIR)"
	rm -rf "$(INSTALL_DIR)/BFS Mounter.app"
	cp -R "$(MOUNTER)" "$(INSTALL_DIR)/"
	$(LSREGISTER) -f "$(INSTALL_DIR)/BFS Mounter.app"

# The helper that mounts disks when they are connected. It does not contain any
# BFS code. Installing it needs root: sudo helper/install.sh install
helper: $(OUT)/BFSHelper

$(OUT)/BFSHelper: helper/BFSHelper.m
	@mkdir -p $(@D)
	clang $(OPT) -fobjc-arc -Wall $(TARGET) \
		-framework Foundation -framework DiskArbitration \
		-framework SystemConfiguration -o $@ $<
	codesign --force --sign - -i org.renkuos.bfs-macos.helper $@

# A package with an installer, for Apple silicon and Intel.
VERSION := $(shell sed -n '/ShortVersion/{n;s/[^0-9.]//g;p;}' opener/Info.plist)
PACKAGE := $(OUT)/bfs-mounter-$(VERSION)
DIST_APP := $(PACKAGE)/files/BFS Mounter.app

dist:
	$(MAKE) ARCH=arm64 OUT=$(OUT)/arm64 app helper
	$(MAKE) ARCH=x86_64 OUT=$(OUT)/x86_64 app helper
	rm -rf $(PACKAGE) $(PACKAGE).tar.gz
	mkdir -p $(PACKAGE)/files/helper
	cp -R "$(OUT)/arm64/BFS Mounter.app" $(PACKAGE)/files/
	for program in BFSMounter bfs-macos; do \
		lipo -create $(OUT)/arm64/$$program $(OUT)/x86_64/$$program \
			-output "$(DIST_APP)/Contents/MacOS/$$program" || exit 1; \
		strip -S "$(DIST_APP)/Contents/MacOS/$$program"; \
	done
	codesign --force --sign - "$(DIST_APP)/Contents/MacOS/bfs-macos"
	codesign --force --sign - "$(DIST_APP)"
	lipo -create $(OUT)/arm64/BFSHelper $(OUT)/x86_64/BFSHelper \
		-output $(PACKAGE)/files/helper/BFSHelper
	strip -S $(PACKAGE)/files/helper/BFSHelper
	codesign --force --sign - -i org.renkuos.bfs-macos.helper \
		$(PACKAGE)/files/helper/BFSHelper
	cp helper/install.sh helper/*.plist $(PACKAGE)/files/helper/
	cp installer/Help.html $(PACKAGE)/files/
	cp installer/install.sh installer/README.txt LICENSE $(PACKAGE)/
	COPYFILE_DISABLE=1 tar -C $(OUT) -czf $(PACKAGE).tar.gz \
		bfs-mounter-$(VERSION)

test: all
	RENKU_SOURCE=$(RENKU_SOURCE) BFS_MACOS=$(abspath $(OUT))/bfs-macos \
		python3 tests/run.py

clean:
	rm -rf $(OUT)

.PHONY: all app install-app helper dist test clean

-include $(shell find $(OUT) -name '*.d' 2>/dev/null)
