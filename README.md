# bfs-macos

Mounts volumes of the Be File System, as used by BeOS, Haiku and RenkuOS, on
macOS. Read-only. There is nothing to install and no kernel extension: a small
program reads the volume with the BFS code of RenkuOS, and serves it to the NFS
client that is part of macOS.

## Building

Needs the Xcode command line tools and a RenkuOS source tree, by default in
`../Source`. The BFS code is compiled from there and is not part of this
repository.

    make                              # or make RENKU_SOURCE=/path/to/tree
    make test                         # needs bfs_shell built in that tree

The result is `objects/bfs-macos`.

## Using it

    bfs-macos list haiku.iso          # the BFS volumes of an image or disk
    bfs-macos mount haiku.iso         # mounts it in ~/BFS
    bfs-macos mount -p 2 /dev/disk4 /some/directory
    bfs-macos unmount ~/BFS/Haiku

Images can be bare volumes or have an MBR, GPT, or Apple partition table. Images
of QEMU (QCOW2) work as well, if they do not need another file and are not
encrypted, and so do BeOS CDs with BFS after an ISO 9660 file system. Disk devices
of real disks belong to root, so those need `sudo`; the files then still belong
to the user who called it.

NFS version 3 has no extended attributes, so there is a command for the
attributes of BFS. It works on the device, whether it is mounted or not:

    bfs-macos attrs haiku.iso /home                 # lists them
    bfs-macos attrs haiku.iso /home SYS:NAME        # writes one to stdout

`ls` and `cat` do the same for directories and files.

To find out why an installation failed, `logs` saves the system logs, the crash
reports on the desktop, the kernel settings, and a list of the packages to a new
folder on the desktop. More paths can be added with `-a`:

    bfs-macos logs ~/BFS/RenkuOS                    # or an image or disk
    bfs-macos logs -a home/test-results ~/BFS/RenkuOS

Network settings are left out, as they have passwords in them. Logs can still
have private details, so look through them before you post them.

## A package for others

    make dist

makes `objects/bfs-mounter-<version>.tar.gz`, for Apple silicon and Intel, with
macOS 13 or later. Its `install.sh` asks what to install, or takes options, and
removes everything again with `--uninstall`. The instructions for users are
`installer/README.txt` and `installer/Help.html`. The programs are not signed
with an Apple developer account; the installer explains what that means for
downloaded copies.

## Opening images from Finder

    make install-app                  # installs ~/Applications/BFS Mounter.app

BFS Mounter mounts a BFS image you open with it, in `~/BFS` as above, and
shows it in Finder. An image that is mounted already is just shown again. An
image without BFS goes to macOS's own DiskImageMounter, as if the app were not
there. Started on its own, the app offers to open an image, to save logs, and
to show its help. Eject the volume in
Finder when you are done.

Files ending in `.image` (Haiku and RenkuOS images) open with it by
double-click. For `.iso` and `.img`, choose *Open With* in Finder's context
menu, or make it the default: *Get Info*, *Open with*: BFS Mounter, *Change
All...*. Other images then still mount as before, through DiskImageMounter.
`.img` shares its file type with `.dmg`, so that covers `.dmg` too.

## USB sticks and other disks

macOS offers to initialize a disk with BFS, as it does not know the file
system. *Ignore* is the right answer: *Initialize* leads to erasing it. A helper
can mount such disks when they are connected. It uses the BFS Mounter in
`/Applications`, or else the one in `~/Applications`:

    make helper
    sudo helper/install.sh install    # or uninstall

Volumes are mounted in `~/BFS` of the user who is logged in, and shown in
Finder. Eject them there before you unplug the disk, or write to it with
another program. To mount an ejected volume again, reconnect the disk.

Finder shows them on the desktop and in the sidebar, under `BFS`, if
*Connected servers* is on in its settings, under *General* and *Sidebar*.
Without that, use `bfs-macos unmount ~/BFS/<name>`.

The helper runs as root, since nobody else may read disks. It only looks for the
magic numbers of BFS and opens the disk; the BFS code runs as the user. Its
messages are in `/var/log/bfs-macos-helper.log`.

## Good to know

- Nothing is ever written to the device, which is opened read-only. If a
  volume was not unmounted cleanly, its journal is replayed in memory.
- Do not mount a volume that something else is writing to, such as the disk of
  a running virtual machine. What you see would be inconsistent.
- All files belong to the user who mounts the volume.
- If the server crashes, as it can with a damaged volume, the volume is
  unmounted. Its messages are in `~/Library/Logs/bfs-macos.log`
  (`/var/log/bfs-macos.log` with `sudo`).
- The server only listens on the local machine, and only answers the user who
  mounted the volume and root.
- Volumes of BeOS for PowerPC work as well, but their journal is not
  replayed. There is a warning if that would have been necessary.

## How it is made

- `core`, `include/bfscore`: a library that reads BFS volumes. `DeviceHost.cpp`
  puts the BFS code on top of the `BlockDevice` interface, `Volume` is what
  front ends use.
- `nfs`: the NFS server.
- `app`: the command line program, which also looks after the mount.
- `opener`: BFS Mounter. `helper`: the launch daemon that mounts disks.
- `installer`: the installer and instructions of the package.
- `tests`: `run.py` is the test suite. `fuzz.py` reads damaged volumes with
  `objects/walk` (`make objects/walk`).

The library does not know about NFS. A native FSKit module would replace `nfs`
and `app`, with a `BlockDevice` that reads from an `FSBlockDeviceResource`.

For a build with sanitizers:

    make OUT=/tmp/bfs-asan SANITIZE=-fsanitize=address,undefined

## License

MIT, see `LICENSE`.
