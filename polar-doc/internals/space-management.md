# Space Management — Developer Reference

This document describes how PolarFS tracks allocated space: where the
allocation metadata lives on disk, how it is cached and updated, how blocks
are chosen, and what happens when a file grows or shrinks. For the
user-level picture, see [Data layout](../architecture.md#data-layout) and
[Metadata journal](../architecture.md#metadata-journal).

Source files named here are in `src/pfs_core/` unless another directory is
given. KB, MB and GB are powers of 1024.

## Overview

- Space is allocated to files in fixed **4 MB blocks**. The disk is divided
  into **10 GB chunks**, and the first block of each chunk holds that
  chunk's metadata.
- Every block has one **block tag**, a 128-byte metadata object. Its
  `mo_used` flag is the only persistent record of whether the block is
  allocated. PolarFS keeps no allocation bitmap on disk.
- A block tag records the file that owns the block and the block's position
  in that file. The tags of one file form a doubly linked list that starts
  at the file's inode. The inode itself holds no block index.
- At mount time all metadata of all chunks is loaded into memory and stays
  there. The free-space bitmaps and the per-file block indexes exist only
  in memory and are derived from the tags.
- Metadata changes are made in transactions. A commit appends the new
  contents of each changed object to the journal; the chunk metadata is
  rewritten later in batches.
- Extending a file by writing takes two transactions: one allocates the
  blocks, and a second publishes the new file size after the data has been
  written.
- Freed blocks are handed out again first, and otherwise discarded on the
  device in the background.

## On-disk layout

### Chunks and blocks

![Layout of the device: 10 GB chunks of 2560 blocks; block 0 of each chunk holds a header and three metadata arrays](../images/space-chunk-layout.svg)

`pfs mkfs` (`src/pfs_tools/cmd_mkfs.cc`) formats the device as a whole
number of chunks. The sizes are constants in `pfs_impl.h`:

| Constant | Value | Meaning |
|----------|-------|---------|
| `PBD_CHUNK_SIZE` | 10 GB | Size of a chunk |
| `PFS_BLOCK_SIZE` | 4 MB | Allocation unit |
| `PBD_SECTOR_SIZE` | 4 KB | I/O unit assumed to be written atomically |
| `PFS_FRAG_SIZE` | 16 KB | Largest single device I/O |
| `PFS_NBT_PERCHUNK` | 2560 | Blocks, and block tags, per chunk |
| `PFS_NIN_PERCHUNK` | 2048 | Inodes per chunk |
| `PFS_NDE_PERCHUNK` | 2048 | Directory entries per chunk |

Block 0 of every chunk is reserved for metadata, so each chunk offers 2559
data blocks. The metadata block contains a header sector followed by three
fixed-size arrays, called *metasets* in the code:

| Offset in chunk | Contents | Objects | Sectors |
|-----------------|----------|---------|---------|
| `0x0` | Chunk header (`pfs_chunk_phy_t`) | — | 1 |
| `0x1000` | Block tags (`MT_BLKTAG`) | 2560 | 80 |
| `0x51000` | Directory entries (`MT_DIRENTRY`) | 2048 | 64 |
| `0x91000` | Inodes (`MT_INODE`) | 2048 | 64 |
| `0xd1000` | Unused | — | 815 |

That is 836 KB of metadata per chunk. The number of inodes and directory
entries is fixed when the chunk is formatted and grows only when chunks are
added. The ASCII drawing at the top of `cmd_mkfs.cc` shows outdated sizes.

### Chunk header

`pfs_chunk_phy_t` (`pfs_meta.h`) sits at the start of the first sector.

| Field | Meaning |
|-------|---------|
| `ck_magic` | `0x5046534348` (`PFS_CHUNK_MAGIC`). On chunk 0 the [format version](#format-versions) is added to it |
| `ck_chunksize`, `ck_blksize`, `ck_sectsize` | Geometry |
| `ck_number` | Index of this chunk |
| `ck_nchunk` | Number of chunks in the file system. Mounting uses the value from chunk 0 |
| `ck_physet[MT_NTYPE]` | One `pfs_metaset_phy_t` per object type: absolute device address `ms_sectbda`, `ms_nsect` and `ms_objsize` (128). Entry 0 is unused |
| `ck_checksum` | CRC32C of the header |

`pfs_meta_check_chunk()` verifies the checksum, the magic, and the chunk and
sector sizes, and exits the process on a mismatch.

### Metadata objects

All three kinds of metadata share the 128-byte container
`pfs_metaobj_phy_t`, 32 to a sector:

| Offset | Size | Field | Meaning |
|--------|------|-------|---------|
| 0 | 8 | `mo_number` | Object number, fixed by `mkfs` |
| 8 | 8 | `mo_version` | Unused |
| 16 | 8 | `mo_next` / `mo_head` | Next object in the list; on an inode, the first object of its list |
| 24 | 8 | `mo_prev` / `mo_tail` | Previous object; on an inode, the last object of its list |
| 32 | 1 | `mo_type` | `MT_BLKTAG` (1), `MT_DIRENTRY` (2) or `MT_INODE` (3). Set by `mkfs` and never changes |
| 33 | 1 | `mo_used` | 1 if the object is allocated |
| 34 | 2 | `mo_padding` | — |
| 36 | 4 | `mo_checksum` | CRC32C of the object. A zero checksum is not checked |
| 40 | 88 | `mo_data` | Type-specific payload |

`mo_number` is `(chunk << shift) | index`, where `shift` is the number of
bits needed for the object count rounded up to a power of two: 12 for block
tags and 11 for inodes and directory entries. Block tag numbers therefore
have gaps: chunk 0 uses 0–2559 and chunk 1 starts at 4096. The macros
`ONO2CKNO` and `ONO2OID` in `pfs_meta.h` describe a different encoding and
are not used.

A link value of 0 means "none". Object 0 of each type is reserved, so it
never appears in a list.

### Block tags

The payload of a block tag is `pfs_blktag_phy_t` (32 bytes):

| Offset | Size | Field | Meaning |
|--------|------|-------|---------|
| 0 | 8 | `bt_ino` | Inode that owns the block |
| 8 | 8 | `bt_blkid` | Index of the block within the file |
| 16 | 4 | `bt_dstatus` | [Discard state](#discarding-freed-blocks): `BDS_NONE` (0), `BDS_READY` (1), `BDS_INP` (2) |
| 20 | 4 | `bt_ndiscard` | Number of times discard was started; reset on allocation |
| 24 | 4 | `bt_holelen` | Length of the [block hole](#holes) |
| 28 | 4 | `bt_holeoff` | Offset of the block hole within the block |

The code uses three names for a block's position:

- `btno` is the tag's `mo_number`.
- `blkno` is the block's index on the device: `chunk * 2560 + index`. The
  device address is `blkno * 4 MB`. `btno2blkno()` and `blkno2btno()` in
  `pfs_mount.cc` convert between the two.
- `blkid` is the block's index in the file: `file offset / 4 MB`.

For example, tag 4101 is index 5 in chunk 1, so its `blkno` is 2565 and its
data starts at byte 10,758,389,760 of the device.

### Inodes

The payload of an inode is `pfs_inode_phy_t` (72 bytes, `pfs_inode.h`):

| Offset | Size | Field | Meaning |
|--------|------|-------|---------|
| 0 | 1 | `in_type` | `PFS_INODET_NONE` (0, free), `PFS_INODET_FILE` (1), `PFS_INODET_DIR` (2) |
| 1 | 1 | `in_flags` | Unused |
| 4 | 4 | `in_pvtid` | Private ID for `PFS_FEATURE_PVTID`, which the current format does not enable |
| 8 | 8 | `in_deno` | The directory entry naming this inode; `INVALID_DENO` once unlinked |
| 16 | 8 | `in_nlink` | 1, or 0 once unlinked. Hard links are not supported |
| 24 | 8 | `in_nblock` | Number of allocated blocks |
| 32 | 8 | `in_size` | File size in bytes |
| 40 | 8 | `in_atime` | Not an access time; used as a change counter, see [Writing to a file](#writing-to-a-file) |
| 48 | 8 | `in_ctime` | Change time, seconds |
| 56 | 8 | `in_mtime` | Modification time, seconds |
| 64 | 8 | `in_btime` | Creation time in microseconds. Open files remember it to detect a reused inode number |

`mkfs` reserves inode 0 for the root directory, inode 1 for `.pfs-paxos`
and inode 2 for `.pfs-journal`, along with directory entries 0–2. Both
internal files are ordinary files with fully written blocks. With the
default 1 GB journal they occupy 257 blocks.

### Directories

Directories use no data blocks. The list of a directory inode holds
directory entries (`pfs_direntry_phy_t` in `pfs_dir.h`), and `in_size` grows
by 128 bytes per entry. An entry stores up to 64 bytes of the name; names of
64 characters or more continue in extension entries chained through
`de_extdeno`. When no inode or directory entry is left, creating a file
fails with `EPFS_FILE_2MANY` (1001).

### Format versions

The format version is `ck_magic - PFS_CHUNK_MAGIC` of chunk 0
(`pfs_version.cc`):

| Version | Features |
|---------|----------|
| 0 | None |
| 1 | `PFS_FEATURE_BLKHOLE`: block holes |
| 2 | Adds `PFS_FEATURE_EXTNAME`: long file names. Current version |
| 3 | Adds `PFS_FEATURE_PVTID`. Defined in the table but not in use |

`pfs` tools run with the version found on disk. Every other mount runs with
version 2, and if it is read-write, `pfs_version_upgrade()` rewrites an
older version on disk.
A disk with a newer version than the binary supports is refused with
`ENOTSUP`.

## How a file maps to blocks

![On disk, an inode heads a linked list of block tags in allocation order; in memory, an index by file block maps each to a device block](../images/space-file-mapping.svg)

### On disk

The blocks of a file are the tags in the list that starts at the inode's
`mo_head`. `pfs_meta_list_insert()` appends new tags at the tail, so the
list is in allocation order, which can differ from the order in the file.
Each tag's `bt_blkid` gives its position. The tags of a file, and its inode,
can be in any chunks.

Appending a block to a non-empty file changes three objects: the new tag,
the previous tail tag and the inode. Removing a block from the middle of the
list changes up to four.

### In memory

Walking a list for every I/O would be slow, so the in-memory inode
`pfs_inode_t` (`pfs_inode.cc`) keeps an index by `blkid`.
`pfs_inode_build_findex()` builds it by walking the list once when the inode
is loaded.

The index has two levels. `in_blk_tables` is an array of pointers to vectors
of 16 `pfs_dblk_t` entries, so one vector covers 64 MB of the file. Vectors
are created on demand, which keeps sparse files cheap. Each entry holds:

| Field | Meaning |
|-------|---------|
| `db_blkno` | Device block, or 0 if the file block is not allocated |
| `db_holeoff`, `db_holelen` | Copy of the tag's hole fields |
| `db_rpl_ver` | Inode replay version at which the mapping or hole last changed |

`pfs_inode_map()` looks up an entry. It returns `blkno` 0 for an unallocated
block, and a hole offset of `INT_MAX` for an allocated block without a hole.

In-memory inodes are cached in `mnt_inodetree`. When the cache holds more
than `inodetree_lru_size` inodes (65536 by default), unused ones are
evicted.

## Loading metadata at mount

`pfs_mount()` in `pfs_mount.cc` prepares the in-memory state in this order:

1. `pfs_meta_load_all_chunks()` reads the header of chunk 0 to learn the
   number of chunks, then loads the metadata of every chunk. Loading runs in
   `loadthread_count` threads (clamped to 8–64). For each metaset it checks
   the checksums and builds the chunk's [allocation node](#block-allocation).
2. `pfs_version_select()` picks the format version, and
   `pfs_version_upgrade()` updates it on disk if needed.
3. `pfs_init_anode()` links the per-chunk allocation nodes under one root
   per object type.
4. `pfs_load_log()` replays the journal into the cache.
5. `pfs_meta_bd_build_index()` collects the blocks waiting for discard.
6. On a read-write mount by anything other than a `pfs` tool,
   `pfs_bd_start()` starts the discard thread and `pfs_orphans_reclaim()`
   frees [orphaned inodes](#deleting-a-file).

The cached metasets take 832 KB per chunk, roughly 83 MB per TB of disk.

## Block allocation

![Allocation first reuses a block waiting for discard; otherwise it picks the chunk with the most free blocks and scans its free bitmap](../images/space-allocator.svg)

### Allocation tree

Free objects of each type are tracked by a two-level tree of `pfs_anode_t`
(`pfs_alloc.cc`). The root is `mnt_anode[type]` and each leaf is the
`ms_anode` of one chunk's metaset.

| Field | Meaning |
|-------|---------|
| `an_nall` | Total number of objects |
| `an_nfree` | Number of free objects. The root holds the sum over the leaves |
| `an_next` | Leaf only: index at which the next search starts |
| `an_free_bmp` | Leaf only: bitmap of free objects, built from `mo_used` at load time |
| `an_shift` | Leaf only: bits used for the index in `mo_number` |

The same tree resolves an object number to its cached object in
`pfs_meta_get()`. `pfs info -d 2` and `pfsadm info` print these nodes.

### Choosing a block

`pfs_metaobj_alloc_blktag()` in `pfs_meta.cc` chooses a block:

1. If the tree of blocks waiting for discard (`mnt_bdroot[BDS_READY]`) is
   not empty, it takes the block at the root of that tree, whichever chunk
   it is in. This saves a discard.
2. Otherwise `pfs_anode_alloc()` selects the chunk with the most free
   blocks. Ties go to the lowest chunk number.
3. In that chunk it scans forward from `an_next`, wrapping around, and takes
   the first free block that is not in the `BDS_INP` state. `an_next` moves
   past the chosen block.
4. If every free block in the chunk is being discarded, it tries the
   following chunks in order. If none has a usable block, the caller gets
   `ENOSPC`.

The new tag gets `bt_dstatus = BDS_NONE` and a hole covering the whole
block. `pfs_inode_add()` then fills in `bt_ino` and `bt_blkid`, appends the
tag to the inode's list, increments `in_nblock` and updates the in-memory
index.

Freeing a block (`pfs_metaobj_free_blktag()`) clears `mo_used` and the hole
fields, sets `BDS_READY`, and moves `an_next` back to the freed index if
that is lower. `bt_ino` and `bt_blkid` keep their old values, which
[replay](#replay-on-read-only-hosts) relies on. Inodes and directory entries
use the same tree search without the discard steps.

### Placement consequences

The allocator balances free space across chunks and ignores locality:

- On a freshly formatted disk with several chunks, consecutive blocks of a
  file rotate through the chunks.
- After `growfs`, new blocks come from the new chunks until their free
  counts drop to the level of the old ones.
- Recently freed blocks are reused before any others.

## Updating metadata

### Transactions

Every change to a metadata object goes through a write transaction
(`pfs_tx.cc`), bracketed by `tls_write_begin()` and `tls_write_end()`. The
transaction is bound to the calling thread.

To modify an object, the code creates a `pfs_txop_t` with `pfs_tx_new_op()`,
fetches the object with that op (for example `pfs_meta_get_blktag()`), edits
it, and finishes with `pfs_tx_done_op()`. The pointer it gets refers to a
private copy, so the shared cache is untouched until commit. Several ops on
the same object in one transaction share one copy and produce one log entry.
`pfs_tx_done_op()` recomputes `mo_checksum`.

The allocation counters, bitmaps, discard trees and the in-memory block
index are updated immediately, before commit. If the transaction fails,
`pfs_tx_rollback()` restores the counters, bitmaps and discard trees from
the unchanged cache and marks the affected inodes stale, so that their
index is rebuilt on next use. Because only a rolled-back inode op triggers
that, every transaction that changes a file's block index must include the
inode.

A transaction with no ops ends without any I/O.

### Locking

- `in_mtx` protects an in-memory inode. It must be taken before the metadata
  lock; `pfs_inode_lock()` asserts this.
- `mnt_meta_rwlock` protects all cached metadata of the mount. A write
  transaction takes it exclusively on its first metadata access and holds it
  until the commit has finished, including the journal I/O. Metadata
  transactions on one mount therefore run one at a time.
- `in_mtx_rpl` protects the in-memory index against concurrent replay.

File operations call `tls_write_end()` after releasing `in_mtx`. Between the release
and the end of the commit, the in-memory inode is ahead of the committed
state. `pfs_inode_sync()`, which file operations call first, makes
other threads wait while any of these holds:

- `in_nblk_ip` is non-zero: blocks are being added or removed.
- `in_nblk_modify` is non-zero: hole fields are being changed.
- `in_size != in_size2`: a new size is pending.
- Another thread has a pending `in_write_modify` from a write in progress.

Commit callbacks clear these conditions after the metadata lock is dropped.
If an operation still finds its inode stale, it fails with `EAGAIN` and the
API layer retries it.

### Commit and journal trim

![Commit appends log entries to .pfs-journal, advances the head in .pfs-paxos, updates the cache and records dirty sectors; a later trim writes the sectors and advances the tail](../images/space-tx-commit.svg)

`pfs_tx_submit()` hands the transaction to the log thread (`pfs_log.cc`),
which performs steps 1–4 for every commit:

1. `pfs_tx_log()` appends one log entry per changed object to
   `.pfs-journal`, a circular file of fixed size (1 GB by default).
2. `pfs_log_commit()` advances `head_txid`, `head_lsn` and `head_offset` in
   the journal header (`pfs_leader_record_t`, the first sector of
   `.pfs-paxos`). This single-sector write is the commit point. Entries
   beyond the head are ignored after a crash.
3. `pfs_tx_apply()` copies the new objects into the cache.
4. `pfs_log_add_trimentry()` records the affected metadata sectors in the
   current trim group.

Later, `pfs_log_trim()` writes the metadata back:

5. Each dirty sector of the oldest trim group is written to its place in the
   chunk.
6. `tail_txid` and `tail_offset` in the header are advanced past that group,
   freeing journal space.

A log entry is a 256-byte `pfs_logentry_phy_t`:

| Field | Meaning |
|-------|---------|
| `le_obj_val` | Complete new contents of the object |
| `le_lsn` | Sequence number of the entry |
| `le_sector_bda` | Device address of the sector holding the object |
| `le_txid` | Transaction ID |
| `le_obj_idx` | Index of the object within the sector |
| `le_checksum` | CRC32C of the entry |
| `le_more` | 1 if more entries of the same transaction follow |

Because entries are full after-images, replaying them is idempotent. A
crash during step 5 is harmless: the same entries are replayed at the next
mount.

The log thread keeps two trim groups (`pfs_trimgroup_t`). The working group
collects sectors, each sector once however often it changes. When it reaches
`trimgroup_ntx_threshold` transactions (20000) or
`trimgroup_nsect_threshold` sectors (32768), it becomes the waiting group
and a new working group starts. The waiting group is written out once the
new working group has also reached a threshold. Such trims are at least
`log_trim_interval` seconds (10) apart, unless the working group
holds `trimgroup_ntx_threshold_hard` transactions (39999). Keeping one full
group back leaves read-only hosts time to catch up.

A trim is forced when the journal has no room for the next transaction and
by `pfs flushlog`. Unmounting does not trim, so the metadata sectors in the
chunks are usually behind the journal even after a clean shutdown.

Commits do not flush the device write cache. `pfsdev_flush()` is called only
by `fsync`; see [Durability](../architecture.md#durability).

Several comments and code paths in `pfs_log.cc`, `pfs_tx.cc` and
`pfs_inode.cc` deal with conflicts between concurrent writers. They are
left over from an earlier design. Today the read-write host treats its own
copy of the journal header as authoritative
(`pfs_log_paxos_try_acquire()`).

### Replay on read-only hosts

A read-only mount applies the writer's log entries with `pfs_meta_redo()`.
`pfs_txop_redo()` overwrites the cached object and returns the change in
`mo_used`, which corrects the allocation counters. Per-type hooks then
update the derived state:

- For a block tag, `pfs_meta_inode_change_findex()` finds the cached inode
  through `bt_ino` and adds, updates or removes the index entry for
  `bt_blkid` (`pfs_inode_sync_blk_meta()`). This is why freed tags retain
  both fields. Discard transitions are skipped.
- For an inode, `pfs_inode_sync_meta()` updates the cached size of a file.
  Cached directories are marked stale and rebuilt on next use.

Each replayed transaction increments `in_rpl_ver` of the inodes it touched.
See [How read-only hosts follow the writer](../architecture.md#how-read-only-hosts-follow-the-writer)
for when replay runs and how reads validate their mappings.

## Extending a file

### Writing to a file

`_pfs_pwrite()` in `pfs_api.cc` and `_pfsd_pwrite_svr()` in
`src/pfsd/pfsd_api.cc` both run a write in three phases:

![A write allocates missing blocks in one transaction, writes the data outside any transaction, and publishes the new size and cleared holes in a second transaction](../images/space-write-flow.svg)

1. **Allocate.** `pfs_file_allocate()` with `FALLOC_FL_KEEP_SIZE` calls
   `pfs_inode_add()` for every unallocated block in the range. All of them
   are committed in one transaction. The file size stays the same.
2. **Write data.** `pfs_file_write()` maps each block and writes to it with
   `pfs_blkio_write()`, outside any transaction. If the write reaches into a
   [block hole](#holes), it also zero-fills the rest of the hole. The growth
   in size and the cleared holes are recorded in the inode's
   `in_write_modify`.
3. **Publish.** `pfs_inode_writemodify_commit()` turns `in_write_modify`
   into a second transaction: one op per cleared hole and always one op for
   the inode. `pfs_inode_change()` sets the new size, `in_ctime` and
   `in_mtime`. If the size is unchanged and `in_ctime` already equals the
   current second, it increments `in_atime` so that the inode visibly
   changes. After the commit a callback copies `in_size2` to `in_size`.

What a write within one block costs depends on where it lands:

| Write | Transactions | Log entries |
|-------|--------------|-------------|
| Overwrite inside written data | 0 | 0 |
| Append inside a block that has no hole | 1 | 1 (inode) |
| Write into the hole of an allocated block | 1 | 2 (tag, inode) |
| Append into a new block | 2 | 3 (new tag, previous tail, inode), then 2 (tag, inode) |

The first block of an empty file costs one entry less, because there is no
previous tail.

An overwrite changes no metadata, so it leaves `in_mtime` alone. To keep
metadata transactions off the write path, preallocate with `fallocate`
without `FALLOC_FL_KEEP_SIZE` and either write to each block once or use
`FALLOC_FL_NO_HIDE_STALE`.

If the process crashes or the I/O fails between phases 1 and 3, the new
blocks stay allocated beyond the end of the file and their holes remain
intact. The file keeps its old size and contents. The next write to that
range reuses the blocks, and a truncate frees them. If another thread frees
a block between phases 1 and 2, `pfs_file_write()` returns `EAGAIN` and the
whole write is retried.

### Preallocating with fallocate

`fallocate` runs only phase 1, for the whole requested range in a single
transaction. Blocks that are already allocated are left as they are. No data
is written.

| Mode | Effect |
|------|--------|
| 0 | Allocates the missing blocks and extends the file to `offset + len` if that is larger |
| `FALLOC_FL_KEEP_SIZE` | Allocates the missing blocks and keeps the file size |
| `FALLOC_FL_NO_HIDE_STALE` (`0x4`) | Newly allocated blocks get no hole |

`FALLOC_FL_NO_HIDE_STALE` comes from `<linux/falloc.h>`. It saves the
zero-fill and the metadata update on the first write to each block. In
exchange, reads return whatever the device held before, so the caller must
overwrite the range before reading it.

Other mode bits are not checked. A punch-hole request
(`FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE`), for example, succeeds and
allocates any missing blocks in the range.

Blocks kept beyond the end of the file count towards `in_nblock` and
`st_blocks`. Any later `truncate` frees those that lie past the new end,
including a truncate to the current size or to a larger one.

A large `fallocate` produces one log entry per block and holds the metadata
lock for the duration. Unlike truncate, it is not split into steps.

### Truncating

`pfs_file_truncate()` handles both directions:

- **Growing** only raises `in_size`. No blocks are allocated, and the new
  range reads as zeros.
- **Shrinking** frees every block past the new end with
  `pfs_inode_del_from()`. If the new end falls inside the written part of
  the last block, `pfs_inode_expand_dblk_hole()` moves that block's hole
  start back to the new end. The cut-off bytes stay on the device but are
  hidden, so growing the file again exposes zeros.

A shrink of more than `file_shrink_size` bytes (10 GB by default and at
most) is split into steps of that size, each in its own transaction. This
bounds the size of a transaction. After a crash partway through, the file
has an intermediate size.

## Holes

PolarFS has two kinds of holes, and reads from both return zeros without
device I/O:

- An **unallocated block** inside the file, left by a growing truncate or a
  write past the end.
- A **block hole**, the unwritten tail of an allocated block, described by
  `bt_holeoff` and `bt_holelen`. A hole always extends to the end of the
  block: `bt_holeoff + bt_holelen == 4 MB`. A cleared hole is stored as
  `bt_holeoff = 4 MB, bt_holelen = 0`.

![A new block is entirely a hole; the first write into the hole zero-fills the rest of it; truncating moves the hole start back](../images/space-block-hole.svg)

A newly allocated block is entirely a hole, so allocation writes no data.
The first write that ends past `bt_holeoff` fills the hole eagerly:
`pfs_file_write()` writes zeros from `bt_holeoff` to the start of the data,
then the data, then zeros up to the end of the block, and clears the hole.
The first small write to a fresh block therefore writes all 4 MB. Later
appends in the same block only update the file size.

`in_mtx` is held during that I/O so that no concurrent write can be
overwritten by the zeros. Writes that stay inside the written prefix release
`in_mtx` during I/O and can run in parallel.

The comment above `MAX_NFD_LIMIT` in `pfs_file.cc` describes the older
behaviour, where each write shrank the hole only up to the end of the data.
Partly filled holes of that kind can still exist on disks written by older
versions; the next write into such a hole clears it.

On a version 0 file system handled by a tool, both hole fields are zero and
every allocated block counts as fully written.

## Releasing space

### Deleting a file

Unlinking a file takes three transactions, or two if the file is empty:

1. `pfs_dir_del()` removes the directory entry, sets `in_deno` to
   `INVALID_DENO` and `in_nlink` to 0. The inode is now an orphan
   (`PHYIN_ISORPHAN`).
2. `pfs_file_release()` truncates the file to zero, in as many steps as
   needed. An empty file skips this transaction.
3. `pfs_inode_release()` frees any remaining blocks and the inode itself.

The space is released immediately, even if the file is still open. Later
I/O on such a descriptor fails with `ENOENT`. A `rename` that replaces an
existing file releases the replaced file the same way.

If a crash interrupts this sequence, `pfs_orphans_reclaim()` scans all
inodes on the next read-write mount or promotion to read-write and finishes
the job. Mounts made directly by `pfs` tools skip this scan.

### Discarding freed blocks

![Discard states of a block: allocated, waiting for discard, discard in progress, free](../images/space-discard-states.svg)

Freeing a block sets `bt_dstatus` to `BDS_READY` and adds it to
`mnt_bdroot[BDS_READY]`. Until the discard thread picks it up, the allocator
prefers it for reuse.

The discard thread (`pfs_bd_thread_entry()` in `pfs_mount.cc`) runs on
read-write mounts, except those made directly by `pfs` tools. Every `discard_interval` seconds (5) it:

1. Moves up to `discard_ninp` blocks (500) out of the `BDS_READY` tree.
2. Commits a transaction that sets them to `BDS_INP`. From here on the
   allocator skips them, although they still count in `an_nfree`.
3. Issues one 4 MB `ioctl(BLKDISCARD)` per block with `pfsdev_trim()`,
   outside any transaction.
4. Commits a transaction that sets them to `BDS_NONE`.

Each batch thus costs two transactions and two log entries per block. With
`diskdev_trim_enable=0` the ioctl is skipped, but the state transitions and
their transactions still happen.

Blocks found in `BDS_INP` at mount, left by an interrupted batch, are
handled first. The thread waits `discard_period` seconds (100) and then
discards all of them again.

## Growing the file system

`pfs growfs` (`pfs_grow()` in `cmd_mkfs.cc`) formats the new chunks exactly
as `mkfs` does and then updates `ck_nchunk` in the headers of the existing
chunks, from the last one down to chunk 0. Mounts read the count from chunk
0, so the new chunks become visible with the final write. This bypasses the
journal.

A running mount notices the new chunks only through `pfs_mount_growfs()`,
which loads their metadata and rebuilds the roots of the allocation trees.
Every host has to do this; see [Growing a disk](../usage.md#growing-a-disk).
Shrinking a file system is not supported.

## Accounting and inspection

- `stat` reports `st_blksize` of 4 MB and `st_blocks` equal to
  `in_nblock * 8192` (in 512-byte units). Block holes are counted as used.
- `du` (`pfs_inodephy_diskusage()`) counts whole blocks too, except for
  files with at most `du_nblk_limit` blocks (1 by default). For those it
  sums only the non-hole bytes of blocks within the file size and rounds up
  to 128 KB. Since the first write clears the whole hole, this mostly
  matters for blocks that were preallocated and never written, which count
  as zero, and for blocks cut short by a truncate.
- The API has no `statfs` call. Free space is available from `pfs info` or
  `pfsadm info` as `nfree` of the block tag tree.

| To inspect | Use |
|------------|-----|
| Free and total blocks, inodes, directory entries | [`pfs info -d 2`](../tools.md#info), [`pfsadm info`](../monitoring.md#pfsadm) |
| Mapping of a file's blocks and their holes | [`pfs map`](../tools.md#map) |
| Indexes of allocated objects within each chunk | [`pfs usedinfo`](../tools.md#usedinfo) |
| Chunk headers and individual objects | [`pfs dumpfs`](../tools.md#dumpfs) |
| Recent metadata changes | [`pfs dumple`](../tools.md#dumple) |

`pfs dumpfs -m` mounts the file system read-only and replays the journal, so
it shows the committed state. Without `-m`, `dumpfs` reads the chunks
directly, and the free and used counts it prints miss changes that are
still only in the journal. `pfs map` covers only offsets below the file
size; blocks preallocated beyond it are visible through `dumpfs -m` and
`usedinfo`.

## Code paths

| Symbol | File | Description |
|--------|------|-------------|
| `chunk_init`, `metaset_init`, `pfs_grow` | `src/pfs_tools/cmd_mkfs.cc` | Format and grow chunks |
| `pfs_meta_load_all_chunks` | `pfs_meta.cc` | Load chunk metadata into memory |
| `pfs_metaobj_alloc_blktag`, `pfs_metaobj_free_blktag` | `pfs_meta.cc` | Allocate and free a block |
| `pfs_anode_alloc`, `pfs_anode_free` | `pfs_alloc.cc` | Generic allocation tree |
| `pfs_meta_list_insert`, `pfs_meta_list_delete` | `pfs_meta.cc` | Maintain an inode's object list |
| `btno2blkno`, `blkno2btno` | `pfs_mount.cc` | Convert between tag and block numbers |
| `pfs_inode_add`, `pfs_inode_del_from` | `pfs_inode.cc` | Attach and detach file blocks |
| `pfs_inode_build_findex`, `pfs_inode_map` | `pfs_inode.cc` | Build and query the in-memory index |
| `pfs_inode_sync` | `pfs_inode.cc` | Wait for pending changes, reload stale inodes |
| `pfs_file_allocate`, `pfs_file_write`, `pfs_file_truncate` | `pfs_file.cc` | File-level allocation, writing, resizing |
| `pfs_inode_writemodify_commit` | `pfs_inode.cc` | Commit size and hole changes after a write |
| `pfs_tx_end`, `pfs_tx_submit` | `pfs_tx.cc` | Finish a transaction |
| `pfs_log_handle_write`, `pfs_log_commit` | `pfs_log.cc` | Commit to the journal |
| `pfs_log_trim` | `pfs_log.cc` | Write metadata sectors back |
| `pfs_meta_redo` | `pfs_meta.cc` | Apply a replayed log entry |
| `pfs_file_release`, `pfs_orphans_reclaim` | `pfs_file.cc`, `pfs_mount.cc` | Release deleted files |
| `pfs_bd_thread_entry`, `pfs_bd_discard` | `pfs_mount.cc` | Background discard |
| `pfs_mount_growfs` | `pfs_mount.cc` | Pick up new chunks in a running mount |

## Known limitations

1. If a `BLKDISCARD` ioctl fails, `pfs_bd_discard()` gives up on the batch
   and leaves its blocks in `BDS_INP`, outside both discard trees. They stay
   unavailable until the file system is mounted again, although `pfs info`
   counts them as free. On a device that does not support discard, every
   batch of freed blocks is lost this way unless `diskdev_trim_enable=0`.
2. `pfs_bd_execute()` stores `discard_period` as an I/O deadline with
   `pfs_tls_set_ttl()`, but nothing reads that deadline. In practice the
   option only sets the pause before retrying leftover `BDS_INP` blocks.
3. `pfs fstrim` (`pfs_mount_fstrim()`) selects blocks without removing them
   from `mnt_bdroot`. `pfs_meta_bd_mark_inp()` refuses to mark blocks that
   are still in that tree, and the forced mode discards them anyway. The
   device space is released, but the tags keep their state. Each `fstrim`
   run discards the same blocks again and logs two unchanged copies of every
   tag, and the next read-write mount discards or reuses them as if `fstrim`
   had not run.
4. A single transaction must fit in the journal. `pfs_log_handle_write()`
   aborts the process otherwise, and `fallocate` does not limit its range.
   With the default 1 GB journal the limit is about four million log
   entries, or 16 TB of blocks. A smaller journal set with `mkfs -l` lowers
   it.
5. One global metadata lock, held across journal I/O, serializes all
   metadata updates of a mount.
