BFS Mounter for macOS
=====================

Reads disks and disk images of BeOS, Haiku and RenkuOS on a Mac, for example to
get the logs of a failed installation from a USB stick. It never writes to them.

Needs macOS 13 or later, on Apple silicon or Intel.


Installing
----------

Open Terminal, go to this folder, and run:

    sh install.sh

It asks what to install:

  - the app (always)
  - mounting USB sticks and other disks when they are connected. This is a small
    helper that runs as root, since only root may read disks. It only looks for
    BFS and opens the disk. The code that reads BFS runs as you.
  - the command bfs-macos for Terminal
  - opening .iso files with BFS Mounter

Do not run it with sudo: it asks for your password when it needs it. To see what
it would do, add --dry-run. "sh install.sh --help" shows all options.

This is a test version that is not signed with an Apple developer account. If you
downloaded it with a browser, the installer tells you what that means and asks
before it does anything about it.


Using it
--------

Connect a BFS disk, and Finder shows its files. IF MACOS SAYS THAT THE DISK IS
NOT READABLE, CHOOSE IGNORE. "Initialize" leads to erasing it.

To save the logs of an installation, open BFS Mounter from the Applications
folder, choose "Save Logs", and then the volume in the BFS folder in your home
folder. Look through the files before you post them.

files/Help.html has the full instructions. The app shows them too, with "Help".


Removing it
-----------

    sh install.sh --uninstall


License
-------

MIT, see LICENSE. The code that reads BFS is from Haiku and RenkuOS.
