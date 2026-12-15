# Overview

Awide PolarFS (PolarFS, PFS) is a user-space file system that lets several
hosts share one block device. It is the storage layer of
[Awide Polar](https://github.com/awide-labs/polar), a PostgreSQL-based
database with separate compute and storage: the primary and its replicas run
on different hosts but read and write the same data files on a shared disk,
so replicas don't need their own copy of the data.

PolarFS is derived from the open-source
[PolarDB File System](https://github.com/ApsaraDB/PolarDB-FileSystem) by
Alibaba Cloud.

## Key concepts

**Shared disk.** A block device attached to several hosts at once, for
example an NVMe-oF or iSCSI volume. Making the device available on every
host is outside the scope of PolarFS; PolarFS only needs it to appear as the
same block device on each of them.

**PBD (PolarFS block device).** The disk as PolarFS sees it, identified by
the device name under `/dev`, such as `nvme1n1`. Paths in PolarFS start with
it: `/nvme1n1/data/file`.

**Host ID.** A small integer that identifies a host on the disk. Every host
that mounts the disk needs its own ID. The maximum number of hosts is set
when the disk is formatted.

**One writer, many readers.** One host mounts the disk read-write (RW); any
number of hosts mount it read-only (RO) and see the writer's changes. An RO
mount can be promoted to RW, for example when a replica becomes the primary.

**RW lease.** A record on the disk that keeps a second host from mounting RW
while the current writer is alive, and lets another host take over after the
writer fails. See [RW Lease](rw-lease.md).

**Metadata journal.** Metadata changes are written as transactions to a
journal on the disk, which keeps them atomic and lets RO hosts follow the
writer. See [Architecture](architecture.md#metadata-journal).

**Chunk.** The disk is formatted, grown and backed up in 10 GB chunks.

## Components

| Component | What it is |
|---|---|
| `pfsdaemon` | The PolarFS daemon (pfsd). One runs per disk on every host and does the file system work for all local clients |
| libpfsd | The client library applications link to use PolarFS; it talks to `pfsdaemon`. See [Application API](api.md) |
| libpfs | The file system library inside `pfsdaemon` and the `pfs` tool |
| `pfs` | Command-line tool to format disks, manage files and inspect metadata. See [`pfs` Tool Reference](tools.md) |
| `pfsadm` | Command-line client of the daemon's admin socket: statistics and runtime configuration. See [Monitoring and Logging](monitoring.md#pfsadm) |
| `pfs-fuse` | Mounts a PolarFS disk as a regular directory through FUSE. See [FUSE](fuse.md) |

`install.sh` and the packages put them in these locations:

| Path | Contents |
|---|---|
| `/usr/local/bin/pfs`, `/usr/local/bin/pfsadm` | Command-line tools |
| `/usr/local/polarstore/pfsd/bin/` | `pfsdaemon`, `pfs-fuse`, and the start, stop, clean and FUSE mount scripts |
| `/usr/local/polarstore/pfsd/conf/pfsd_logger.conf` | Daemon log configuration |
| `/usr/local/polarstore/pfsd/include/pfsd_sdk.h`, `/usr/local/polarstore/pfsd/lib/libpfsd.a` | Client library |
| `/usr/local/polarstore/pfs_core/` | libpfs headers and static library |
| `/etc/polarfs.conf` | File system options, see [Configuration](configuration.md) |
| `/var/log/pfsd-<pbdname>/pfsd.log` | Daemon log |

## Limitations

- Only one host can write to a disk at a time.
- The only storage backend is a block device. Paths and tools accept a
  "cluster" name for historical reasons; the only one implemented is `disk`.
- PolarFS is not a general-purpose POSIX file system. There are no symbolic
  or hard links (`pfsd_readlink()` always fails with `EINVAL`), and file
  ownership and permissions are not stored (`pfsd_chmod()` and
  `pfsd_chown()` succeed without doing anything).
- The libpfsd API is synchronous, and a single request is at most 4 MB.
- Block, chunk and sector sizes are fixed.

## Relation to upstream and to published material

Awide PolarFS started from the open-source PolarDB File System and differs
from it in several ways, among others:

- a new client–daemon IPC built on shared memory queues, with zero-copy I/O;
- `fsync` flushes the device write cache instead of doing nothing (see
  [Durability](architecture.md#durability));
- the RW lease, which prevents two hosts from writing at once;
- a Python 3 version of `pfsadm` and many fixes, listed in the
  [changelog](../CHANGELOG.md).

Published material about PolarFS mostly describes other versions. The VLDB
2018 paper
[*PolarFS: An Ultra-low Latency and Failure Resilient Distributed File System for Shared Storage Cloud Database*](https://www.vldb.org/pvldb/vol11/p1849-cao.pdf)
describes the Alibaba Cloud version, built around PolarStore, ChunkServers,
ParallelRaft and PolarCtrl, none of which is open source; of the paper, only
the libpfs API description applies here. The FAST'20 presentation on
[PolarFS and ScaleFlux computational storage](https://www.usenix.org/conference/fast20/presentation/cao-wei)
covers further proprietary variants.

The source code still contains traces of the other storage backends: the
device type enumeration in `pfs_devio.h` lists POLAR (PolarStore, as in the
paper) and PANGU (Alibaba's
[Pangu](https://www.alibabacloud.com/blog/pangu-the-high-performance-distributed-file-system-by-alibaba-cloud_594059)
distributed file system) besides DISK, but only DISK is implemented.
