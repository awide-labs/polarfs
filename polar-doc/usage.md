# Usage Examples

Common tasks, with the commands to carry them out. The examples use the disk
`nvme1n1`; commands are run as root. For the options of each `pfs` command,
see the [`pfs` Tool Reference](tools.md).

## Host IDs

Every host that mounts a disk needs a host ID that no other host uses. The
maximum is set when the disk is formatted, with `mkfs -u` (30 by default);
the valid IDs are 1 to that number.

- Give each host its own ID, and don't use the maximum ID for any of them:
  `pfs` commands run without `-H` use the maximum ID.
- `pfs` commands that write (`touch`, `write`, `cp`, `flushlog`, `fstrim`,
  and so on) mount the disk read-write. On a disk shared by several hosts,
  run them with an explicit `-H` that no other host or tool uses at the same
  time.
- `-H` accepts values below 128, even though `mkfs -u` allows up to 254.

Two hosts with the same ID can't see each other's lease records and could
both write to the disk at once, which corrupts the file system. See
[RW Lease deployment requirements](rw-lease.md#deployment-requirements).

## Sharing a disk between hosts

This example sets up a disk shared by three hosts: `host1` writes, `host2`
and `host3` read. The disk is attached to all three and appears as
`nvme1n1` on each.

1. Install PolarFS on every host, as in the [Quick Start](quickstart.md).

2. Make sure the hosts meet the
   [RW lease deployment requirements](rw-lease.md#deployment-requirements):
   synchronized clocks, and the same `paxos_lease_duration` and
   `paxos_clock_skew_max` in `/etc/polarfs.conf` everywhere.

3. Format the disk once, on any one host:

   ```bash
   pfs -C disk mkfs -u 10 nvme1n1
   ```

4. Start the daemon on every host:

   ```bash
   /usr/local/polarstore/pfsd/bin/start_pfsd.sh -p nvme1n1
   ```

5. Write on `host1` with host ID 1:

   ```bash
   echo "written on host1" | pfs -C disk -H 1 write /nvme1n1/shared.txt
   ```

6. Read on `host2` with host ID 2:

   ```bash
   pfs -C disk -H 2 read /nvme1n1/shared.txt
   ```

A write from a second host while the first one holds the disk read-write
fails:

```
pfs touch: mount nvme1n1 failed: device busy (RW lease held by another host) (err=-16)
```

`pfs` commands release the disk when they exit. A database keeps its mount
for as long as it runs: the primary mounts read-write, and replicas mount
read-only with their own host IDs.

To see which host holds the disk read-write:

```bash
pfs -C disk lease nvme1n1
```

See [Inspecting lease state](rw-lease.md#inspecting-lease-state-pfs-lease)
for the output.

## Failing over to another host

When the read-write host stops, another host can take over:

- After a clean shutdown, the lease is released and another host can mount
  read-write at once.
- After a crash, the lease must expire first: another host's read-write
  mount waits until the old record is `paxos_lease_duration` +
  `paxos_clock_skew_max` + 1 seconds old, 33 seconds by default, and then
  succeeds.

A replica that has the disk mounted read-only is promoted with
`pfsd_remount()`; see [Application API](api.md#mounting) and
[RW Lease](rw-lease.md#recovery-after-crash).

## Growing a disk

PolarFS grows in whole 10 GB chunks. The file system can stay in use while
it grows.

1. Grow the block device on the storage side, and make sure every host sees
   the new size:

   ```bash
   blockdev --getsize64 /dev/nvme1n1
   ```

2. Find the current number of chunks, `nchild` in the output of `pfs info`:

   ```bash
   pfs -C disk info nvme1n1
   ```

   ```
   Blktag Info:
    (0)allocnode: id 0, shift 0, nchild=3, nall 7680, nfree 1897, next 0
   ...
   ```

3. Compute the new number of chunks: the device size in bytes divided by
   10737418240, rounded down. For a device grown from 30 GB to 50 GB, that
   is 5.

4. Format the new chunks, giving the old and the new number:

   ```bash
   pfs -C disk growfs -o 3 -n 5 nvme1n1
   ```

5. Mounts made after this point see the new space. A running application
   picks it up by calling `pfsd_mount_growfs()` on every host where it has
   the disk mounted.

See [`growfs`](tools.md#growfs) for the error cases.

## Copying a file system to another disk

`pfs fscp` copies all used blocks of one disk to another disk, block for
block:

```bash
pfs fscp -w 8 nvme1n1 nvme2n1
```

- The destination must be at least as large as the source; if it is larger,
  run `growfs` on it afterwards.
- No host may have the destination mounted, and nothing should write to the
  source while the copy runs.
- The copy starts without lease holders, so its first read-write mount
  doesn't wait for anything.

Add `-c` to verify each copied chunk by checksum. See [`fscp`](tools.md#fscp).

## Backing up and restoring chunks

`pfs chunk` writes chunks to standard output and reads them back from
standard input, so backups can be piped to a file or another program.

Back up all three chunks of `nvme1n1` to a file:

```bash
pfs -C disk chunk -m backup -c 0 -e 3 nvme1n1 > /var/tmp/nvme1n1.bak
```

Restore them to another disk:

```bash
pfs -C disk chunk -m restore -c 0 -e 3 nvme2n1 < /var/tmp/nvme1n1.bak
```

For a consistent backup, stop writes to the disk while it runs. No host may
have the destination mounted during a restore. See [`chunk`](tools.md#chunk).

## Reclaiming free space on thin-provisioned storage

With `diskdev_trim_enable=1`, the default, PolarFS discards freed blocks on
the device in the background, so thin-provisioned storage gets the space
back. To discard all unused blocks at once, for example after turning the
option on, run `fstrim -a` as the only writer of the file system:

```bash
pfs -C disk -H 1 fstrim -a nvme1n1
```

Without `-a`, `fstrim` discards only freed blocks that are still waiting
for background discard. Blocks freed while `diskdev_trim_enable=0` are
normally no longer waiting, so they need `-a`.

See [`fstrim`](tools.md#fstrim).

## Inspecting metadata

These commands read the disk directly and help with troubleshooting:

```bash
pfs -C disk info nvme1n1              # allocation of blocks, directory entries and inodes
pfs -C disk map /nvme1n1/shared.txt   # where the blocks of a file are on the disk
pfs -C disk dumple nvme1n1            # metadata journal entries
pfs -C disk dumpfs nvme1n1            # chunk headers and object counts
pfs -C disk dumpfs -m -t 3 nvme1n1    # metadata objects (here, inodes)
```

`info`, `map` and `dumpfs -m` replay the journal, so they show every
committed change. Plain `dumpfs` reads the chunks directly. The chunk
headers it prints are current, but the free and used counts at the end can
be outdated, because committed changes reach the chunks only when the
journal is trimmed. For current counts, use `info`, or run `flushlog` first
to write the journal out. `flushlog` mounts the disk read-write, so run it
with a free host ID while no other host has the disk mounted read-write:

```bash
pfs -C disk -H 1 flushlog nvme1n1
```

## Accessing PolarFS as a directory

`pfs-fuse` mounts a disk as a directory, so that ordinary tools can work with
its files. See [FUSE](fuse.md).
