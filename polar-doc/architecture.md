# Architecture

This page describes how PolarFS is put together and how data flows from an
application to the shared disk. It assumes the concepts introduced in the
[Overview](overview.md).

## Components and data path

On every host that uses a shared disk:

- The application, such as Awide Polar, links **libpfsd** and calls its
  POSIX-like API (`pfsd_open()`, `pfsd_pread()`, and so on).
- libpfsd passes each call to **`pfsdaemon`** (pfsd), the PolarFS daemon
  running on the same host, over shared memory.
- pfsd executes the call with **libpfs**, the file system library, which
  manages files, directories, space and the metadata journal.
- libpfs reads and writes the **block device** (`nvme1n1` in the examples)
  with asynchronous direct I/O.

[![PolarDB compute layer and PolarFS data path (libpfsd, pfsd, libpfs, block device)](images/data-path.svg)](images/data-path.svg)

One pfsd runs per disk on each host and serves all PolarFS clients on that
host: the database, the `pfs` tool, and `pfs-fuse`. It mounts the disk once
and shares the mount among its clients.

A few `pfs` subcommands bypass the daemon and use libpfs directly; see
[`pfs` command-line options](configuration.md#pfs-command-line-options).

### libpfsd and libpfs

The two libraries have similar names and similar APIs, but play different
roles:

- **libpfs** (`pfs_api.h`) is the file system itself: file and space
  management on a block device, and the building blocks for sharing it
  (metadata transactions, journaling, the RW lease). It is linked into pfsd
  and into the `pfs` tool.
- **libpfsd** (`pfsd_sdk.h`) is the client library applications use. It does
  no file system work itself; it forwards calls to pfsd. This is what makes
  PolarFS usable from multi-process applications such as PostgreSQL, while
  libpfs itself is thread-based.

The VLDB paper about PolarFS describes a MySQL-based system and only knows
libpfs; pfsd and libpfsd appear to have been added for PostgreSQL.

See [Application API](api.md) for the libpfsd calls.

## Client-daemon communication

libpfsd and pfsd talk through shared memory:

1. When a client mounts the disk, it connects to the daemon's UNIX socket,
   `/var/run/pfsd-<pbdname>.socket`. The two sides exchange file descriptors
   of shared memory regions: the daemon's request queues and the client's
   memory pools.
2. For each call, the client puts a request descriptor, and the data for
   writes, into its own shared memory, and enqueues a pointer to it into one
   of the daemon's queues, preferring the queue associated with its CPU.
3. A daemon worker thread picks the request up, executes it, writes the
   result into the same shared memory, and wakes the client.

No data goes through the socket after the connection is set up. The number
of queues and worker threads is set with the `-q` and `-w`
[`pfsdaemon` options](configuration.md#pfsdaemon-command-line-options).

The details, including the queue implementation and the history of the
mechanism, are in [Client–Daemon IPC](internals/ipc.md).

## Shared disk, one writer

Any number of hosts can mount a disk, but only one of them read-write (RW) at
a time; the others mount it read-only (RO). Each host mounts with its own
**host ID**, which identifies it on the disk.

The RW host is protected by the **RW lease**, a record on the disk that the
RW host renews every second. A second host trying to mount RW is refused
while the lease is alive, and can take over once it expires, for example
after a crash. See [RW Lease](rw-lease.md) for how this works and the
requirements it places on hosts and clocks.

An RO mount can be promoted to RW without unmounting, which is how a standby
database becomes the primary.

## Metadata journal

Metadata changes (creating files, allocating blocks, and so on) are recorded
as transactions in the metadata journal before they are applied, which makes
them atomic. The journal consists of two files in the root directory of
every PolarFS file system:

- `.pfs-journal` holds the log entries.
- `.pfs-paxos` holds the journal header in its first sector, followed by one
  sector per host with that host's [RW lease](rw-lease.md) record. Despite
  the name, the journal header has nothing to do with Paxos; the lease
  records are written with a Disk Paxos protocol, see the
  [RW lease developer reference](internals/rw-lease-internals.md).

A transaction is committed when its log entries are written to
`.pfs-journal` and the header in `.pfs-paxos` is updated. The metadata
sectors in the chunks are updated later, in batches, when the journal is
trimmed (see the `trimgroup_*` and `log_trim_interval`
[options](configuration.md#available-options)). The `pfs flushlog` command
forces this; see [`flushlog`](tools.md#flushlog).

### How read-only hosts follow the writer

Before returning file data, a read-only mount asks its log thread to
poll the journal. By default the log thread reads the header in
`.pfs-paxos` once for the requests already queued. Readers arriving after
the check starts wait for a fresh poll. If the head has advanced, the
log thread applies the new entries from `.pfs-journal` before replying.
It can do this even when the only reader is waiting for a long scan.
The mount also polls every `poll_interval` seconds.

Workers in a wakeup group share one pending POLL per mount. This includes
metadata calls such as `lseek(SEEK_END)`, `fstat` and `open`, reads that
poll first and reads that overlap data I/O with the poll.
The default is eight groups. The daemon assigns each worker
to a group using its worker ID modulo the configured
[`wakeup_concurrency`](configuration.md#changing-options-at-runtime).
Direct libpfs callers use CPU locality to choose among the same number
of groups.

The log thread closes each group before it reads the header. A later
reader starts or joins the next group, even if the previous header read
is still in flight. A metadata caller waits for the reply immediately.
A worker with data I/O in flight waits for its own data first. The first
worker to take the reply shares the result with its peers. This limits
the log thread to waking at most one worker per group.

With the default `log_skip_journal_probe=1`, the log thread can overlap
the next header read with replay. If more polls are queued when replay
starts and no control request is pending, it closes those groups and
submits their header read. It applies the current entries and replies
to the current groups before waiting for that read. It then verifies
the new header and scans forward from the head it just applied.

For a sector-aligned read of up to 1 MiB, the worker checks that the
entire range is mapped and within the file. It records the inode's
replay version and looks up both physical blocks if the read crosses
a block boundary. It queues the data in fragments of up to 16 KiB
into a private buffer and requests one POLL for the whole read.
For example, an aligned 128 KiB scan starting at offset zero can have
eight fragments in flight while the log thread checks the journal.

After the fragments and replay complete, the worker can copy the data
immediately if the inode is still valid and its replay version is unchanged.
If replay touched the inode, the worker checks the file identity, end of
file and the one or two blocks it read. Each cached block records the
inode version at which its physical mapping or hole boundary last changed.
Appending another block leaves those versions intact, even when it
updates the previous block's link in the allocation list.

The worker retries the whole read if either mapping changed since lookup.
This catches a truncate followed by reallocation at the same address.
Rebuilding the inode's block index also invalidates outstanding reads.
Older disk formats without block hole metadata retain the inode-wide
check. Each worker grows its private buffer on demand up to 1 MiB and
retains it until the thread exits.

Holes, unaligned reads, reads past the cached end of file and requests
larger than 1 MiB use the ordinary poll-first path. This avoids copying
large scans through the private buffer. Writable mounts do not perform
speculative reads.

## Data layout

| Unit | Size | Meaning |
|---|---|---|
| Sector | 4 KB | The I/O size the device is expected to write atomically |
| Fragment | 16 KB | The largest I/O PolarFS issues to the device; larger requests are split into fragments |
| Block | 4 MB | The unit of space allocation to files, and the largest request PolarFS accepts |
| Chunk | 10 GB | The unit in which the disk is formatted and grown; each chunk carries its own share of the metadata |

KB, MB and GB here are powers of 1024. All sizes are fixed at build time;
they are stored in the on-disk metadata, but a file system with different
sizes cannot be created.

The file system uses whole chunks only: a disk must be at least 10 GB, and
the space after the last whole 10 GB is not used. The chunk is the unit of
data distribution in the Alibaba Cloud version of PolarFS; here it matters
only for formatting, growing (see [Growing a disk](usage.md#growing-a-disk)),
spreading allocations evenly over the disk, and chunk-level backup.

How allocation metadata is stored and updated is described in
[Space Management](internals/space-management.md).

## I/O behaviour

### Synchronous API, asynchronous internals

The libpfsd API is synchronous: each call returns when the operation is
complete, and there is no way to submit several requests and wait for them
later. Applications get I/O parallelism by issuing calls from several
threads or processes at once, as PostgreSQL does.

Internally, libpfs uses libaio. Requests of 32 KB or more are split into 16
KB fragments submitted in parallel (a 4 MB request becomes 256 fragments),
and the call returns when all of them are complete. This makes large
requests faster, but doesn't change the synchronous model.

### Direct I/O

PolarFS does all device I/O with `O_DIRECT`, bypassing the operating system
page cache. The application's buffers don't take part in device I/O: data is
copied between them and the client's shared memory pool, and the pool
buffers are what reach the device. If a pool buffer isn't aligned the way
`O_DIRECT` requires, libpfs copies the data through a temporary aligned
buffer, at a noticeable cost. The zero-copy calls (`pfsd_pread_zc()`,
`pfsd_pwrite_zc()`) let the application register its own buffer and avoid
the copy into the pool; see [Application API](api.md#zero-copy-io).

Because there is no page cache, the usual PostgreSQL advice of giving
`shared_buffers` 25–40% of RAM doesn't apply to databases on PolarFS. Size
`shared_buffers` the way InnoDB's buffer pool is sized: at least 75% of RAM
on hosts with more than 64 GB.

### Unaligned writes

Writes whose offset or size is not a multiple of 4 KB cause a
read-modify-write: PolarFS reads the whole 4 KB sector, applies the change,
and writes the sector back.

### Durability

`pfsd_fsync()` makes data durable by asking the block device to flush its
write cache. This is controlled by the `diskdev_flush_enable` option, on by
default.

The upstream PolarFS implemented `fsync` as a no-op, presumably because its
cloud storage made every write durable, or on the assumption that direct I/O
needs no flush. Neither holds for a plain block device: `O_DIRECT` only gets
data into the device's cache (see
[this explanation](https://transactional.blog/how-to-learn/disk-io)), and
that cache survives a power loss only if the hardware has power-loss
protection. Whether a software-defined storage stack below the block device
persists a write is a property of that stack. PolarFS therefore flushes the
device cache and makes no assumption about the storage.

Turn `diskdev_flush_enable` off only if you know that every layer below the
block device makes writes durable without a flush.
