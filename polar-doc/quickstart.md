# Quick Start

This page takes you from source code to a working PolarFS file system on a
single host: build and install, format a disk, start the daemon, and work
with files. Sharing the disk between hosts is covered in
[Usage Examples](usage.md#sharing-a-disk-between-hosts).

## Requirements

- Linux on x86-64 or arm64. PolarFS is developed and tested on Rocky Linux
  and Ubuntu.
- A block device of at least 10 GB whose contents you can lose. Formatting
  erases it. The examples use `nvme1n1`.
- Root privileges for installing, formatting and running the daemon.

## 1. Build and install

Install the build dependencies: a C++20 compiler (GCC 11 or later), CMake
3.16 or later, make, and the libaio, FUSE 2 and GoogleTest development
packages.

On Rocky Linux 9:

```bash
sudo dnf install -y epel-release
sudo dnf config-manager --set-enabled crb
sudo dnf install -y gcc gcc-c++ cmake make libaio-devel fuse-devel gtest-devel
```

On Ubuntu 22.04 or later:

```bash
sudo apt-get install -y build-essential cmake libaio-dev libfuse-dev libgtest-dev
```

Build and install from the root of the source tree:

```bash
./autobuild.sh
sudo ./install.sh
```

`autobuild.sh` puts the binaries in `bin/` and the libraries in `lib/`;
`install.sh` copies them to the locations listed in
[Overview](overview.md#components).

To build RPM or DEB packages instead, run `package/rpm/build-rpm.sh` or
`package/deb/build-deb.sh` (they need [fpm](https://fpm.readthedocs.io/)).
The `polarfs` package installs the same files as `install.sh`.

## 2. Format the disk

Find the device:

```bash
lsblk
```

Format it:

```bash
sudo pfs -C disk mkfs nvme1n1
```

`-C disk` selects the block device backend, the only one there is. By
default the file system can be mounted by up to 30 hosts; use `-u` to change
that. If the device already holds a PolarFS file system, `mkfs` refuses with
"already formatted"; add `-f` to format it anyway. See
[`mkfs`](tools.md#mkfs).

## 3. Start the daemon

```bash
sudo /usr/local/polarstore/pfsd/bin/start_pfsd.sh -p nvme1n1
```

The script starts `pfsdaemon` for the disk in the background and prints
`pfsdaemon nvme1n1 start success`. Other `pfsdaemon` options can follow
`-p`, for example `-w 16` for the number of worker threads; see
[`pfsdaemon` command-line options](configuration.md#pfsdaemon-command-line-options).

The daemon logs to `/var/log/pfsd-nvme1n1/pfsd.log`. If it doesn't start,
look there first.

## 4. Work with files

Create a directory, write a file, and read it back:

```bash
sudo pfs -C disk mkdir /nvme1n1/demo
echo "hello, PolarFS" | sudo pfs -C disk write /nvme1n1/demo/hello.txt
sudo pfs -C disk read /nvme1n1/demo/hello.txt
```

List the root directory:

```bash
sudo pfs -C disk ls /nvme1n1/
```

```
  File  1     4194304           Tue Dec 15 20:30:12 2026  .pfs-paxos
  File  1     1073741824        Tue Dec 15 20:30:12 2026  .pfs-journal
   Dir  1     128               Tue Dec 15 20:31:40 2026  demo
total 2105344 (unit: 512Bytes)
```

`.pfs-paxos` and `.pfs-journal` hold the metadata journal and the RW lease
records; leave them alone.

Copy files between the local file system and the disk with `pfs cp`:

```bash
sudo pfs -C disk cp /etc/hosts /nvme1n1/demo/hosts
sudo pfs -C disk cp /nvme1n1/demo/hosts /tmp/hosts.copy
```

Run `pfs -h` for the list of commands, and see the
[`pfs` Tool Reference](tools.md) for all of them.

## 5. Check the daemon

`pfsadm` talks to the running daemon. List the current file system options:

```bash
sudo pfsadm config -l nvme1n1
```

See [Monitoring and Logging](monitoring.md) for statistics and logs.

## 6. Stop and clean up

Stop the daemon:

```bash
sudo /usr/local/polarstore/pfsd/bin/stop_pfsd.sh nvme1n1
```

The data stays on the disk; start the daemon again to get back to it.

To also remove the daemon's runtime files, run `clean_pfsd.sh`. It stops the
daemon if it is running and **deletes its log directory**:

```bash
sudo /usr/local/polarstore/pfsd/bin/clean_pfsd.sh nvme1n1
```

To uninstall, stop all daemons and run `sudo ./uninstall.sh` from the source
tree, or remove the `polarfs` package.

## Next steps

- [Usage Examples](usage.md): sharing a disk between hosts, growing a disk,
  copies and backups.
- [Application API](api.md): using PolarFS from your own program.
- [Configuration](configuration.md): tuning the file system and the daemon.
- [RW Lease](rw-lease.md): requirements for running several hosts safely.
