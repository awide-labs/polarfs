# Application API

Applications use PolarFS through **libpfsd**, a client library with a
POSIX-like API. Every call is forwarded to the `pfsdaemon` serving the disk
on the same host, so the daemon must be running before the application
mounts the disk. This is how Awide Polar accesses its data files.

## Building

The header and the static library are installed in
`/usr/local/polarstore/pfsd/`:

- `include/pfsd_sdk.h`
- `lib/libpfsd.a`

The library is written in C++; link with a C++ compiler driver, or add the
C++ runtime yourself:

```bash
gcc -I/usr/local/polarstore/pfsd/include -c app.c
g++ -o app app.o -L/usr/local/polarstore/pfsd/lib -lpfsd -lpthread -lrt -ldl
```

## Example

This program mounts the disk read-write, writes a file and reads it back. It
is a trimmed-down version of `src/pfsd/sdk_demo.cc`.

```c
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "pfsd_sdk.h"

int main(void)
{
	const char *pbd = "nvme1n1";
	int hostid = 1;
	char buf[64] = "";

	if (pfsd_mount("disk", pbd, hostid, PFS_RDWR) != 0) {
		fprintf(stderr, "mount failed: %s\n", strerror(errno));
		return 1;
	}

	int fd = pfsd_open("/nvme1n1/hello.txt", O_CREAT | O_RDWR, 0);
	if (fd < 0) {
		fprintf(stderr, "open failed: %s\n", strerror(errno));
		pfsd_umount(pbd);
		return 1;
	}

	pfsd_pwrite(fd, "hello, PolarFS", 14, 0);
	ssize_t n = pfsd_pread(fd, buf, sizeof(buf) - 1, 0);
	printf("read %zd bytes: %s\n", n, buf);

	pfsd_close(fd);
	pfsd_umount(pbd);
	return 0;
}
```

Run it as root (or as a user with access to the daemon's runtime files)
while `pfsdaemon -p nvme1n1` is running.

## Mounting

```c
int pfsd_mount(const char *cluster, const char *pbdname, int hostid, int flags);
int pfsd_umount(const char *pbdname);
int pfsd_remount(const char *cluster, const char *pbdname, int hostid, int flags);
int pfsd_mount_growfs(const char *pbdname);
```

- `cluster` is `"disk"`, the only backend.
- `pbdname` is the disk name, such as `"nvme1n1"`.
- `hostid` is the host ID to mount with, between 1 and the disk's maximum
  host ID. Only one read-write mount can use a given host ID at a time; see
  [Host IDs](usage.md#host-ids).
- `flags` is `PFS_RD` for a read-only mount or `PFS_RDWR` for a read-write
  mount.

A process mounts one disk at a time. A read-write mount acquires the
[RW lease](rw-lease.md) and fails with `EBUSY` while another host holds it.

`pfsd_remount()` with `PFS_RDWR` promotes a read-only mount to read-write
without closing files, which is how a replica becomes the primary. If the
promotion fails, for example because another host still holds the lease, the
mount is in most cases restored to read-only and the error is returned; see
[RO-to-RW promotion](rw-lease.md#ro-to-rw-promotion).

`pfsd_mount_growfs()` makes a mounted file system use the chunks added by
`pfs growfs`; see [Growing a disk](usage.md#growing-a-disk).

`pfsd_umount()` releases the mount and, for a read-write mount, the RW lease.
`pfsd_umount_force()` returns without waiting; the application must not issue
any more I/O after calling it.

## Files and directories

The file and directory calls mirror their POSIX counterparts and report
errors the same way, with `-1` (or `NULL`) and `errno`. Paths are absolute
and start with the disk name: `/nvme1n1/dir/file`.

| Group | Calls |
|---|---|
| Files | `pfsd_creat`, `pfsd_open`, `pfsd_close`, `pfsd_unlink`, `pfsd_rename`, `pfsd_truncate`, `pfsd_ftruncate`, `pfsd_fallocate`, `pfsd_posix_fallocate`, `pfsd_lseek` |
| I/O | `pfsd_read`, `pfsd_write`, `pfsd_pread`, `pfsd_pwrite`, `pfsd_fsync` |
| Metadata | `pfsd_stat`, `pfsd_fstat`, `pfsd_access` |
| Directories | `pfsd_mkdir`, `pfsd_rmdir`, `pfsd_opendir`, `pfsd_readdir`, `pfsd_readdir_r`, `pfsd_closedir`, `pfsd_chdir`, `pfsd_getcwd`, `pfsd_getwd` |
| No-ops | `pfsd_chmod`, `pfsd_fchmod`, `pfsd_chown` succeed and do nothing; `pfsd_readlink` fails with `EINVAL` |

Things that differ from POSIX:

- **Request size.** A single read or write transfers at most 4 MB. Longer
  reads return at most 4 MB, like a short read; longer writes fail with
  `EFBIG`. Split large transfers into 4 MB pieces.
- **Synchronous only.** There is no asynchronous I/O interface. To keep
  several requests in flight, issue them from several threads or processes.
- **Durability.** Data is written with direct I/O, but is durable only after
  `pfsd_fsync()`, which flushes the device's write cache; see
  [Durability](architecture.md#durability).
- **File descriptors** returned by `pfsd_open()` are only valid for libpfsd
  calls; they can't be passed to `read(2)` or `close(2)`.

## Zero-copy I/O

Ordinary `pfsd_pread()` and `pfsd_pwrite()` copy data between the caller's
buffer and libpfsd's shared memory. To avoid that copy, the application can
register its own shared buffer, backed by a file descriptor from
`memfd_create(2)` or `shm_open(3)`, and do I/O directly from it:

```c
int64_t pfsd_register_shared_buffer(int memfd, size_t size);
int pfsd_unregister_shared_buffer(int64_t buf_id);
ssize_t pfsd_pread_zc(int fd, uint64_t buf_id, off_t buf_off, size_t len, off_t off);
ssize_t pfsd_pwrite_zc(int fd, uint64_t buf_id, off_t buf_off, size_t len, off_t off);
```

Register the buffer after `pfsd_mount()`; the call returns a buffer ID.
`buf_off` is the offset of the data within the registered buffer. The ID
survives `pfsd_remount()` but not `pfsd_umount()`: register the buffer again
after the next mount. The zero-copy calls fail with `ENOTSUP` if the running
`pfsdaemon` is too old to support them.

Registration avoids the SDK's copy from its shared memory pool. On
read-only mounts the daemon reads [eligible ranges up to 1 MiB](architecture.md#how-read-only-hosts-follow-the-writer)
into private memory while checking metadata, then copies validated bytes
into the registered buffer at any concurrency. Larger reads poll first
and skip this copy. Unaligned I/O can still require a temporary buffer.

## Other calls

- `pfsd_set_connect_timeout()` sets how long `pfsd_mount()` waits for the
  daemon, in milliseconds (20 seconds by default).
- `pfsd_build_version_get()` returns the library's build version string.
- `pfsd_alloc_shared_mem_pool()`, `pfsd_alloc()` and `pfsd_free()` manage the
  shared memory pools libpfsd uses for requests; applications rarely need
  them. See [Client–Daemon IPC](internals/ipc.md#memory-management).
- `pfsd_sdk_init()` and `pfsd_set_mode()` are deprecated; use `pfsd_mount()`.

## Logging

libpfsd writes its messages to the process's standard error. For a database
server that is usually its own log. See
[Monitoring and Logging](monitoring.md#logs).
