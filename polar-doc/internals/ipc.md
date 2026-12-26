# Client–Daemon IPC — Developer Reference

This document describes how libpfsd clients exchange requests with
`pfsdaemon` on the same host. For the user-level picture, see
[Architecture](../architecture.md#client-daemon-communication).

The current mechanism replaced an older one built on fixed-size queue files
under `/dev/shm/pfsd`. The old mechanism is described at the end of this
document for reference, because its traces still show up in older
deployments, scripts and literature.

## Connection and initialization

`pfsdaemon` creates a UNIX domain socket for the PolarFS block device (PBD)
it serves:

```
/var/run/pfsd-<pbdname>.socket
```

A client connects to that socket; the connection is followed by an
initialization sequence in which both sides exchange file descriptors of
shared memory regions, using `SCM_RIGHTS`:

1. Server to client: file descriptors of the shared memory regions that hold
   the request queues, and metadata describing them (number of queues, queue
   depth).
2. Client to server: mount point information, then file descriptors of the
   client's memory pools and metadata describing them (buffer sizes, pool
   IDs).

![Connection initialization: the client connects, the server sends its queues, the client sends mount point information and its buffers](../images/ipc-connection-init.png)

## Request processing

![Request flow: request descriptors and data buffers live in the client's shared memory pools; the client enqueues pointers to them into the server's queues](../images/ipc-request-flow.png)

1. **Allocation (client).** The client allocates a request descriptor from
   its shared memory pool and fills it in (operation type, offsets, lengths,
   flags). If the request carries data, the client also allocates a data
   buffer from the same pool and stores a reference to it in the descriptor.
2. **Enqueueing (client).** The client builds a pointer to the request out of
   the buffer ID (which shared memory region) and the offset of the
   descriptor within it, and enqueues the pointer into one of the server's
   queues.
3. **Waiting (client).** The client sleeps on a semaphore embedded in the
   request descriptor.
4. **Handling (server).** A worker thread dequeues the pointer, resolves it
   to the descriptor in shared memory, and executes the operation.
5. **Completion (server).** The worker fills in the result fields (status,
   result size) and signals the request's semaphore, waking up the client.

## MPMC queue

Requests are passed through multi-producer multi-consumer queues based on
[rigtorp/MPMCQueue](https://github.com/rigtorp/MPMCQueue), with two changes:

1. The structure layout allows the queue to live in shared memory.
2. Sleeping is implemented with futexes, using a modified
   [folly EventCount](https://github.com/facebook/folly/blob/451e3e91f31ef475f123bed8eaba518907350fd5/folly/synchronization/EventCount.h#L84).
   The only change to EventCount is the use of non-`PRIVATE` futex operations,
   so that waiters and wakers can be in different processes.

![Queue layout in memory: capacity, head, tail, then slots](../images/ipc-queue-layout.png)
![Slot layout in memory: turn, empty event, full event, then the request pointer (buffer ID, offset, size, connection ID)](../images/ipc-slot-layout.png)

## Worker request selection

Several workers can be assigned to one queue. A worker selects the next
request as follows:

1. Try to pull a request from its assigned queue.
2. If that queue is empty, try the other queues. This step has been observed
   to reduce latency, although it may need further tuning.
3. If nothing was found, check the assigned queue once more, then sleep on
   its "empty" event.

## Client queue selection

When a client enqueues a request, it selects a queue as follows:

1. Find the local queue associated with the CPU the current thread runs on,
   using an AccessSpreader-like mapping
   ([folly CacheLocality](https://github.com/facebook/folly/blob/451e3e91f31ef475f123bed8eaba518907350fd5/folly/concurrency/CacheLocality.h)).
2. If the local queue holds fewer than 4 requests, use it.
3. Otherwise pick a random queue, and use it only if it holds fewer requests
   than the local queue plus 2. If it doesn't, use the local queue.

This spreads load across queues and avoids the pathological case where all
clients enqueue to the same queue.

Possible further tuning includes queues ranked by request priority, with
top-priority queues served by busy-polling workers for minimum latency. If
some requests turn out to run much longer than others and hurt latency,
[2DFQ: Two-Dimensional Fair Queuing for Multi-Tenant Cloud Services](https://people.mpi-sws.org/~jcmace/papers/mace20162dfq.pdf)
describes an approach to consider.

## Memory management

Each client brings its own memory buffers, which the server maps into its
address space during connection initialization. Pointers into these buffers
(buffer ID plus offset) are what client and server pass to each other. The
SDK (`pfsd_sdk.h`) exposes the following calls for managing them:

```c
struct pfsd_buf {
	uint64_t buf_id;
	off_t offs;
	void *ptr;
};

/* Create a shared memory pool managed by SharedIndexedMemPool. */
int pfsd_alloc_shared_mem_pool(const char *name, size_t elem_size,
			       size_t capacity, int num_local_lists,
			       int local_list_limit);
/* Allocate memory from one of the pools, and free it. */
struct pfsd_buf pfsd_alloc(size_t total_mem);
void pfsd_free(struct pfsd_buf buf);

/* Zero-copy I/O: register a caller-owned memfd or shm_open buffer. */
int64_t pfsd_register_shared_buffer(int memfd, size_t size);
int pfsd_unregister_shared_buffer(int64_t buf_id);
ssize_t pfsd_pread_zc(int fd, uint64_t buf_id, off_t buf_off, size_t len, off_t off);
ssize_t pfsd_pwrite_zc(int fd, uint64_t buf_id, off_t buf_off, size_t len, off_t off);
```

A client can create any number of pools before it connects to the server.
If it creates none, `pfsd_mount()` creates the default pools below:

| Object size | Number of objects |
|---|---|
| 4 KB | 16384 |
| 8 KB | 8192 |
| 16 KB | 4096 |
| 64 KB | 1024 |
| 256 KB | 256 |
| 1 MB | 64 |
| 4 MB | 16 |

With the ordinary `pfsd_pread()` / `pfsd_pwrite()` calls, data is copied
between the caller's buffer and a pool buffer. The zero-copy calls avoid
that copy by registering a file-descriptor-backed buffer after
`pfsd_mount()`. The daemon can use this buffer directly. On read-only
mounts it can also [overlap a page read with the header
check](../architecture.md#how-read-only-hosts-follow-the-writer) and copy
the validated page into the registered buffer. A registered buffer ID
stays valid across `pfsd_remount()`. Register it again after `pfsd_umount()`
and the next mount.

### SharedIndexedMemPool

A pool class based on
[folly IndexedMemPool](https://github.com/facebook/folly/blob/451e3e91f31ef475f123bed8eaba518907350fd5/folly/IndexedMemPool.h),
changed so that several processes can use it in shared memory. It keeps
per-CPU lists of free objects, which avoids contention between allocating
threads.

## Daemon options

The number of queues and worker threads is set with `pfsdaemon` options, see
[`pfsdaemon` command-line options](../configuration.md#pfsdaemon-command-line-options):

| Option | Description |
|---|---|
| `-q` | Number of queues |
| `-w` | Number of worker threads; must be at least the number of queues |

## History: the old shared-memory IPC

> [!NOTE]
> Everything below describes code that has been removed. It is kept to
> explain the design decisions of the current mechanism and to help read
> older material.

### Queue files

libpfsd and pfsd communicated through shared memory with a custom protocol
modeled after a network client-server protocol. The server "listened" on an
address, a directory under `/dev/shm` (`/dev/shm/pfsd` by default), and
clients "connected" to it. Listening and accepting were implemented by
watching the files in that directory with
[inotify(7)](https://www.man7.org/linux/man-pages/man7/inotify.7.html). The
design aimed at reducing the number of system calls.

![Old IPC: queue files under /dev/shm/pfsd shared by libpfsd clients and pfsd](../images/ipc-old-shm-queues.svg)

There were always 7 queue files, `shm_pfsd-<pbdname>_00` to
`shm_pfsd-<pbdname>_06`, one per request size class:

| Request max. size | Queue file | Channels | Request slots per channel |
|---|---|---|---|
| 4 KB | `shm_pfsd-nvme1n1_00` | 32 | 64 |
| 8 KB | `shm_pfsd-nvme1n1_01` | 32 | 64 |
| 16 KB | `shm_pfsd-nvme1n1_02` | 32 | 64 |
| 64 KB | `shm_pfsd-nvme1n1_03` | 16 | 32 |
| 256 KB | `shm_pfsd-nvme1n1_04` | 4 | 8 |
| 1 MB | `shm_pfsd-nvme1n1_05` | 1 | 2 |
| 4 MB (`PFSD_MAX_IOSIZE`) | `shm_pfsd-nvme1n1_06` | 1 | 2 |

A channel had at most 64 slots because each channel kept a bitmap of free
slots updated with atomic instructions, and 64 bits is the largest value
that can be updated atomically on x86\_64. Channel and slot counts were
chosen so that no queue file exceeded 65 MB:
`RequestMaxSize * Nchannels * Nslots <= 65 * 1024 * 1024`. Queue files
persisted across pfsd restarts and were created on startup if missing.
`clean_pfsd.sh` still removes leftover `shm_pfsd-<pbdname>_*` files.

### Sending requests

To send a request, libpfsd (`pfsd_sdk_alloc_request()`):

1. Picked the first queue whose maximum request size fit the request.
   Requests larger than 4 MB failed.
2. Picked a random channel in that queue with `rand()`, whose statistical
   skew made some channels busier than others, and probed channels
   sequentially from there until one had a free slot.
3. If no channel had a free slot, slept for 10 microseconds and restarted
   the whole search, including the queue choice, which could not change.
4. Allocated a slot by finding a set bit in the channel's free bitmap and
   claiming it with an atomic update, retrying on failure
   (`pfsd_shm_get_request()`).

It then copied write data into the slot, set the slot state to
`REQ_WAIT_REPLY`, and waited for `REQ_WAIT_RELEASE` with a timed wait on a
semaphore of at most 1 second.

### Processing requests

pfsd ran a configurable number of workers (32 by default) in
`pfsd_worker_routine()`. Workers were not mapped to queues: each worker
scanned all channels of all queues for requests, which added overhead and
contention on per-channel mutexes.

The scan was a busy loop, relaxed by sleeping `worker_usleep_us`
microseconds (10 by default) under a peculiar condition: a `busy` counter
was incremented for each channel with work and decremented for each idle
channel, and the worker slept only if the counter was **exactly** 0 after a
full pass. The counter was never reset between passes, so it accumulated
state, which likely explains the "cool down" period observed in
benchmarks, when workers kept using CPU for a while after the load
stopped. Even when idle, each worker used about 7% CPU with the default
setting.

On completion, pfsd set the slot state from `REQ_IN_PROGRESS` to
`REQ_WAIT_RELEASE` and signalled the semaphore; the client copied read data
out and released the slot.

### Worker CPU affinity

pfsd bound worker threads to CPU cores, at most 6 threads per core (16
workers became groups of 5, 5 and 6). Cores were allocated in
`pfsd_worker_affinity_prepare()`, skipping cores considered "busy"
(`pfsd_is_busy_cpu()`): cores 0–2 and cores `ncpu/2 + 1` and `ncpu/2 + 2`,
reserved for PolarStore, which does not exist in the open-source version.
Several pfsd processes on the same host coordinated core allocation through
the shared file `/var/run/pfsd/pfsd.cpuset`, updated with atomic
instructions.

Affinity could be disabled with the `-b 0` switch, which performed better
in benchmarks, and was disabled automatically with `worker_usleep_us=0`.
The option and the affinity code are gone; only a few unused declarations
remain in `pfsd_common.h` and `pfsd_worker.h`. The current
mechanism schedules workers as described in
[Worker request selection](#worker-request-selection).

### `pfsd_shm_tool`

A utility that dumped the queue files and their channels:

```
# /usr/local/polarstore/pfsd/bin/pfsd_shm_tool nvme1n1
```

![Example output of pfsd_shm_tool](../images/pfsd-shm-tool.png)

It was removed together with the old IPC.
