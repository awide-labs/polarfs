# FUSE

`pfs-fuse` mounts a PolarFS disk as an ordinary directory through
[FUSE](https://www.kernel.org/doc/html/latest/filesystems/fuse.html)
(Filesystem in Userspace). Files on the disk can then be used with standard
tools such as `ls`, `cp` and `cat`, and by programs that don't link libpfsd.

`pfs-fuse` is a libpfsd client like any other: the kernel passes file
operations on the directory to `pfs-fuse`, which forwards them to
`pfsdaemon`. Awide Polar doesn't use FUSE; it calls libpfsd directly.

FUSE is meant for convenience and testing. It mounts the disk with host ID
0, which the daemon replaces with the disk's maximum host ID, the ID that
`pfs` commands use by default. Don't use it on a disk that other hosts
mount read-write; see [Host IDs](usage.md#host-ids).

## Requirements

- The FUSE kernel module, loaded with `modprobe fuse` if `lsmod | grep fuse`
  shows nothing.
- FUSE 2 (libfuse 2.9), with its development package at build time
  (`fuse-devel` on Rocky Linux, `libfuse-dev` on Ubuntu). `pfs-fuse` is built
  and installed with the rest of PolarFS.
- `user_allow_other` in `/etc/fuse.conf`, because the mount is made with
  `-o allow_other`.

## Mounting

```bash
sudo /usr/local/polarstore/pfsd/bin/mount_pfs_fuse.sh -p nvme1n1 -c rw /mnt/pfs
```

- `-p` is the disk.
- `-c` is `rw` for a read-write mount or `ro` for a read-only one. A disk can
  have only one read-write FUSE mount on a host.
- The last argument is the mount directory, which must exist.

The script starts `pfsdaemon` for the disk if it isn't running, then starts
`pfs-fuse` with `-o allow_other -o direct_io -o auto_unmount`.

Use the directory as usual:

```bash
echo "hello, PolarFS" > /mnt/pfs/hello.txt
cat /mnt/pfs/hello.txt
ls -l /mnt/pfs
```

The limits of PolarFS apply: there are no symbolic or hard links, and file
ownership and permissions are not stored.

## Unmounting

Unmount one directory, given as an absolute path, or all `pfs-fuse` mounts:

```bash
sudo /usr/local/polarstore/pfsd/bin/umount_pfs_fuse.sh /mnt/pfs
sudo /usr/local/polarstore/pfsd/bin/umount_pfs_fuse.sh all
```

The daemon keeps running. Stop it with `stop_pfsd.sh nvme1n1`, or stop all
daemons on the host with `stop_pfsd.sh` without arguments.

## Supported operations

`pfs-fuse` implements the FUSE operations for files (create, open, read,
write, truncate, ftruncate, fallocate, rename, unlink, fsync, release),
directories (mkdir, opendir, readdir, releasedir, rmdir) and attributes
(getattr, access, utime, utimens; chmod and chown are accepted and do
nothing). It doesn't implement statfs, so `df` doesn't show the disk's
usage; use [`pfs info`](tools.md#info) instead. Links, extended attributes
and file locks are not supported. The full list is `fusepfs_operations` in
`src/pfs_fuse/pfs_fuse.cc`.
