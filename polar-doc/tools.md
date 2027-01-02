# `pfs` Tool Reference

The `pfs` command-line tool formats, grows, copies and inspects PolarFS disks and manages the files and directories on them. This page describes its commands; the options that apply to every command, given before the command name, are listed in [`pfs` command-line options](configuration.md#pfs-command-line-options). For task-oriented examples, see [Usage Examples](usage.md).

## File System Commands

### Overview

| Command | Description | Options |
| --- | --- | --- |
| mkfs | Formats a disk into a file system. | `-u`: specifies the maximum number of hosts to which the file system can be mounted.<br>`-l`: specifies the size of the journal file on the disk.<br>`-s`: accepted but ignored.<br>`-f`: enables forced formatting. |
| growfs | Formats the chunks that are added after a storage capacity expansion. | `-o`: specifies the number of chunks before the storage capacity expansion.<br>`-n`: specifies the number of chunks after the storage capacity expansion.<br>`-f`: enables forced formatting.  |
| info | Queries the metadata of the file system on a disk. | `-d`: specifies the number of levels of the allocation tree to show. |
| dumpfs | Queries the metadata that is stored in one chunk or all chunks on a disk from the super blocks of these chunks. | `-m`: queries the metadata that is stored in one chunk or all chunks on the disk. If you do not configure this option, the system returns the headers of these chunks.<br>`-t`: specifies the type of metadata that you want to query.<br>`-c`: specifies the ID of the chunk whose metadata you want to query.<br>`-o`: specifies the serial number of the Metadata object that you want to query. |
| dumple | Queries the log entries of the journal file on a disk. | `-a`: traverses all visible log entries of the journal file.<br>`-t`: specifies the ID of the log entry that you want to query.<br>`-b`: specifies the serial number of the block tag whose log entries you want to query.<br>`-d`: specifies the serial number of the directory entry whose log entries you want to query.<br>`-i`: specifies the serial number of the inode whose log entries you want to query. |
| lease | Shows the RW lease status for all hosts on a disk. | None. |
| usedinfo | Queries the metadata objects that are in use in one or more chunks on a disk. | `-t`: specifies the type of metadata object that you want to query.<br>`-b`: specifies the ID of the first chunk that you want to query.<br>`-e`: specifies the ID of the chunk after the last chunk that you want to query. |
| flushlog | Writes all log entries of the journal file on a disk to the metadata and trims the journal file. | None. |
| fstrim | Discards the unused blocks of one or more chunks on a disk. | `-b`: specifies the ID of the first chunk.<br>`-e`: specifies the ID of the chunk after the last chunk.<br>`-a`: discards all unused blocks.<br>`-q`: skips the warning. |
| fscp | Copies the file system on a disk to another disk. | `-w`: specifies the number of I/O workers.<br>`-n`: specifies the number of fragments that are copied at a time.<br>`-c`, `--verify`: compares the copied blocks on the source and destination disks byte for byte. The copy continues after a mismatch and then fails.<br>`-S`, `-D`: specify the source and destination clusters. |
| chunk | Backs up one or more chunks of a disk to standard output, or restores them from standard input. | `-m`: specifies the mode: `backup` or `restore`.<br>`-c`: specifies the ID of the first chunk.<br>`-e`: specifies the ID of the chunk after the last chunk.<br>`-f`: enables forced backup or restore. |

### mkfs

- Description: This command is used to format a disk into a file system.
- Options:
   - `-u`: (Optional) specifies the maximum number of hosts to which the file system can be mounted. Hosts use IDs from 1 to this number. Default value: 30. Valid values: 1 to 254.
   - `-l`: (Optional) specifies the size of the journal file in bytes. The value must be a multiple of 512; otherwise, the command fails after it has already formatted the chunks, and you must run `mkfs -f` again. Default value: 1073741824 (1 GiB). The value 0 sizes the journal from the number of chunks on the disk, between 32 MiB and 1 GiB. A size outside that range is used as given, with a warning in the log.
   - `-s`: (Optional) accepted for compatibility but ignored. The sector size is always 4096 bytes.
   - `-f`: (Optional) enables forced formatting.
- Example:

```bash
# Format the nvme1n1 disk into a file system.
# The -C disk option specifies that the disk that you want to format is a local disk. In this example, the name of the local disk is nvme1n1.
$ sudo pfs -C disk mkfs nvme1n1

# If the system returns the "already formatted" message, check that the mkfs command is run in a ready environment. Then, add the -f option following the mkfs command.
$ sudo pfs -C disk mkfs -f nvme1n1

# Format the nvme1n1 disk into a file system. In this example, the file system can be mounted to a maximum of 10 hosts.
$ sudo pfs -C disk mkfs -u 10 nvme1n1
```

### growfs

- Description: This command is used to format the chunks that are added after a storage capacity expansion. The IDs of the chunks that need to be formatted are within the [-o, -n) interval. The `mkfs` command formats the whole disk, so run `growfs` only after the disk itself has grown.
   - The value of `-o` must be the number of chunks in the file system, as shown by the `nchild` parameter of the `info` command. Otherwise, the command fails with "old pbd chunk number mismatch".
   - The value of `-n` must be the size of the disk divided by the chunk size (10 GB).
   - The command refuses to format the chunk with the ID specified by `-o` if it already holds a chunk header, for example after an interrupted `growfs` command, unless you configure the `-f` option.
- Options:
   - `-o`: specifies the number of chunks before the storage capacity expansion.
   - `-n`: specifies the number of chunks after the storage capacity expansion.
   - `-f`: (Optional) enables forced formatting.
- Examples:

```bash
# Format the chunks that are added to the nvme1n1 disk after the storage capacity of the disk is expanded from 10 GB to 30 GB. In this example, the IDs of the chunks are within the [1, 3) interval.
$ sudo pfs -C disk growfs -o 1 -n 3 nvme1n1

# If the system returns the "already formatted" message, check that the growfs command is run in a safe environment. Then, add the -f option following the growfs command.
$ sudo pfs -C disk growfs -o 1 -n 3 -f nvme1n1
```

### info

- Description: This command is used to query the metadata of the file system on a disk: for block tags, directory entries, and inodes, the allocation tree that tracks which of them are free.
- Options:
   - `-d`: (Optional) specifies the number of levels of the allocation tree to show. Default value: 1, which shows only the top level for each metadata type. The value 2 also shows one line for each chunk.
- Examples:

```bash
# Query the metadata of the file system on the nvme1n1 disk.
$ sudo pfs -C disk info nvme1n1
Blktag Info:
 (0)allocnode: id 0, shift 0, nchild=3, nall 7680, nfree 1897, next 0
Direntry Info:
 (0)allocnode: id 0, shift 0, nchild=3, nall 6144, nfree 5974, next 0
Inode Info:
 (0)allocnode: id 0, shift 0, nchild=3, nall 6144, nfree 5974, next 0
# The nchild parameter indicates the number of chunks in the file system. The total storage space of the disk is equal to 10 GB multiplied by the value of the nchild parameter. In this example, the total storage space of the nvme1n1 disk is 30 GB.
# The storage capacity of idle blocks on the disk is equal to 4 MB multiplied by 1,897.
```

### dumpfs

- Description: This command is used to query the metadata that is stored in one chunk or all chunks on a disk from the super blocks of these chunks.
- Options:
   - `-m`: queries the metadata that is stored in one chunk or all chunks on the disk. The command mounts the disk read-only and replays the journal, so the output includes all committed changes. If you do not configure this option, the system returns the headers of these chunks, followed by the numbers of free and used metadata objects. These numbers are read from the chunks directly and can be out of date until the journal is trimmed (see [`flushlog`](#flushlog)).
   - `-t`: specifies the type of metadata that you want to query. The value 1 specifies to query block tags. The value 2 specifies to query directory entries. The value 3 specifies to query inodes.
   - `-c`: specifies the ID of the chunk that stores the metadata you want to query.
   - `-o`: specifies the serial number of the Metadata object that you want to query.
- Examples:

```bash
# Query the headers of all chunks on the nvme1n1 disk and the numbers of free and used metadata objects.
$ sudo pfs -C disk dumpfs nvme1n1
chunk 0:
    ck_magic   0x504653434a
    ck_chunksize 10737418240
    ck_blksize 4194304
    ck_sectsize 4096
    ck_number  0
    ck_nchunk  3
    ck_checksum 2628069786
    ck_physet[MT_BLKTAG].ms_nsect 80
    ck_physet[MT_DIRENTRY].ms_nsect 64
    ck_physet[MT_INODE].ms_nsect 64
    ck_physet[MT_BLKTAG].ms_sectbda 0x1000
    ck_physet[MT_DIRENTRY].ms_sectbda 0x51000
    ck_physet[MT_INODE].ms_sectbda 0x91000
............
type    free    used    total
blktag  7668    12      7680
dentry  6141    3       6144
inode   6141    3       6144

# Query Inode 1 that is stored in Chunk 0 on the nvme1n1 disk.
$ sudo pfs -C disk dumpfs -m -c 0 -t 3 -o 1 nvme1n1
 mo_type    inode
 mo_number  1
 mo_checksum 3315235856
 mo_used    1
 mo_version 0
 mo_head    1
 mo_tail    1
  in_type    1
  in_deno    1
  in_flags   0
  in_pvtid   0
  in_nlink   1
  in_nblock  1
  in_size    4194304
  in_atime   0
  in_ctime   1551271708
  in_mtime   1551271708
```

### dumple

- Description: This command is used to query the log entries of the journal file on a disk.
- Options:
   - `-a`: traverses all visible log entries in the journal file. If you do not configure this option, the system traverses only the valid log entries in the journal file.
   - `-t`: specifies the ID of the log entry that you want to query.
   - `-b`: specifies the serial number of the block tag whose log entries you want to query.
   - `-d`: specifies the serial number of the directory entry whose log entries you want to query.
   - `-i`: specifies the serial number of the inode whose log entries you want to query.
- Examples:

```bash
# Query all log entries in the journal file on the nvme1n1 disk. These include the log entries that are trimmed.
$ sudo pfs -C disk dumple -a nvme1n1
 le_txid    1
 le_lsn     1
 le_sector_bda 10737750016
 le_obj_idx 0
 le_checksum 3912500790
 le_more    1
  mo_type    direntry
  mo_number  2048
  mo_checksum 1467810822
  mo_used    1
  mo_version 0
  mo_next    0
  mo_prev    2
    de_name    largefile
    de_dirino  0
    de_ino     2048
    de_extdeno 0
...
 le_txid    2
 le_lsn     6
 le_sector_bda 10738012160
 le_obj_idx 0
 le_checksum 278390252
 le_more    0
  mo_type    inode
  mo_number  2048
  mo_checksum 3233154735
  mo_used    1
  mo_version 0
  mo_head    528385
  mo_tail    528385
    in_type    1
    in_deno    2048
    in_flags   0
    in_pvtid   0
    in_nlink   1
    in_nblock  1
    in_size    0
    in_atime   0
    in_ctime   1551337605
    in_mtime   1551337605
# The command writes the number of log entries found to the PFS log, for example: number of log entries hit: 6 / 2097152 (all in journal)

# Traverse only the valid log entries in the journal file on the nvme1n1 disk to find Log Entry 2 that records an update to Inode 2048.
$ sudo pfs -C disk dumple -t 2 -i 2048 nvme1n1
 le_txid    2
 le_lsn     6
 le_sector_bda 10738012160
 le_obj_idx 0
 le_checksum 278390252
 le_more    0
  mo_type    inode
  mo_number  2048
  mo_checksum 3233154735
  mo_used    1
  mo_version 0
  mo_head    528385
  mo_tail    528385
    in_type    1
    in_deno    2048
    in_flags   0
    in_pvtid   0
    in_nlink   1
    in_nblock  1
    in_size    0
    in_atime   0
    in_ctime   1551337605
    in_mtime   1551337605
# The command writes the number of log entries found to the PFS log, for example: number of log entries hit: 1 / 6 (valid)
```

### lease

- Description: This command is used to show the RW lease status for all hosts on a disk: which host (if any) currently holds the cross-host RW lease, with lease age, expiry countdown, ballot numbers, and generation counters.
- Options: None.
- Examples:

```bash
# Show RW lease status for the nvme1n1 disk.
$ sudo pfs -C disk lease nvme1n1
```

See [Inspecting Lease State](rw-lease.md#inspecting-lease-state-pfs-lease) in the RW lease guide for example output and the meaning of each field, and [Deployment Requirements](rw-lease.md#deployment-requirements) for the configuration and clock requirements that every host using the RW lease, PFS tools included, must meet.

### usedinfo

- Description: This command is used to query the metadata objects of one type that are in use in one or more chunks on a disk. For each chunk, the command prints the number of objects that are in use and their serial numbers, 10 per line.
- Options:
   - `-t`: specifies the type of metadata object that you want to query. The value `b` specifies block tags. The value `d` specifies directory entries. The value `i` specifies inodes.
   - `-b`: (Optional) specifies the ID of the first chunk that you want to query. Default value: 0.
   - `-e`: (Optional) specifies the ID of the chunk after the last chunk that you want to query. The chunks whose IDs are within the [-b, -e) interval are queried. By default, all chunks up to the last one are queried.
- Examples:

```bash
# Query the inodes that are in use in Chunk 0 of the nvme1n1 disk.
$ sudo pfs -C disk usedinfo -t i -b 0 -e 1 nvme1n1
chunk 0 has used 4 objects:
     0      1      2      3
```

### flushlog

- Description: This command is used to write all log entries of the journal file on a disk to the metadata on the disk and to trim the journal file until it contains no log entries. The command mounts the disk in read/write mode, so it acquires the RW lease and fails with `EBUSY` while another host holds the lease (see the [RW lease guide](rw-lease.md)).
   - A metadata change is committed when its log entries are written to the journal file and the journal header in `.pfs-paxos` is updated. The changed metadata sectors in the chunks are written later, when the journal is trimmed: the sectors are written, and then the start of the journal is moved past the transactions they belong to. Trimming the journal is unrelated to the device-level trim (discard) that the `fstrim` command issues.
   - The journal is not trimmed after every change but in batches: when many transactions have accumulated since the last trim (tens of thousands by default; see the `trimgroup_*` and `log_trim_interval` options) or when the journal runs out of space. Until then, committed transactions accumulate in the journal: the metadata in the chunks is out of date, read-only hosts read the changes from the journal, and a host that mounts the disk after a crash replays them.
   - Run this command to write all committed changes to the metadata in the chunks, for example before you read the free and used object counts that `dumpfs` without `-m` takes from the chunks directly. The chunk headers themselves are not changed through the journal. `info`, `map` and `dumpfs -m` replay the journal and do not need this command. After the command, `dumple` shows no log entries; `dumple -a` still shows them.
- Options: None.
- Examples:

```bash
# Write the journal of the nvme1n1 disk to the metadata.
$ sudo pfs -C disk flushlog nvme1n1
```

### fstrim

- Description: This command is used to discard the unused blocks of the chunks whose IDs are within the [-b, -e) interval on a disk. The command must be the only writer of the file system. It mounts the disk in read/write mode, so it acquires the RW lease and fails with `EBUSY` while another host holds the lease (see the [RW lease guide](rw-lease.md)). The usage text of the command asks you to specify the host ID by using `-H`; without it, the maximum host ID allowed for the disk is used.
   - Before it starts, the command prints a warning and waits 3 seconds, unless you configure the `-q` option.
- Options:
   - `-b`: (Optional) specifies the ID of the first chunk whose unused blocks you want to discard. Default value: 0.
   - `-e`: (Optional) specifies the ID of the chunk after the last chunk whose unused blocks you want to discard. By default, all chunks up to the last one are processed.
   - `-a`: (Optional) discards all unused blocks, including blocks that have already been discarded. By default, only the unused blocks that have not been discarded are discarded.
   - `-q`: (Optional) skips the warning and the 3-second wait.
- Examples:

```bash
# Discard the unused blocks of all chunks on the nvme1n1 disk as host 1.
$ sudo pfs -C disk -H 1 fstrim nvme1n1

# Discard all unused blocks of Chunk 1 and Chunk 2 on the nvme1n1 disk without the warning.
$ sudo pfs -C disk -H 1 fstrim -b 1 -e 3 -a -q nvme1n1
```

### fscp

- Description: This command is used to copy the file system on a disk to another disk. The command copies all blocks that are in use on the source disk to the same addresses on the destination disk, one chunk per I/O worker. The number of I/O workers is at most the number of chunks. Then, it clears the copied RW lease records of the source's hosts on the destination disk (see [Copying a filesystem with `fscp` or chunk restore](rw-lease.md#copying-a-filesystem-with-fscp-or-chunk-restore)).
   - The chunk size of both disks must be the same, and the destination disk must not be smaller than the source disk. If the destination disk is larger, run the `growfs` command on it after the copy.
   - The command overwrites the destination disk without checking whether it holds a file system. No host may have the destination disk mounted while the command runs, and no host should write to the source disk.
- Options:
   - `-w`: (Optional) specifies the number of I/O workers. Default value: 2. Valid values: 2 to 36. Values outside this range are silently changed to the nearest valid value.
   - `-n`: (Optional) specifies the number of 16 KB fragments of a block that are copied at a time. Default value: 8. Valid values: 8 to 256. Values outside this range are silently changed to the nearest valid value.
   - `-c`, `--verify`: (Optional) after each chunk is copied, reads its blocks back from the source and destination disks and compares them byte for byte. If a block differs, the command reports the block and the offset of the first differing byte on the terminal and in the log file `/var/log/pfs-<destination>.log`, and continues the copy. After all chunks are copied, the command reports the number of differing blocks and fails. It stops comparing after 100 differing blocks. This option makes the copy more reliable but slower. `--crc_check` is accepted as a deprecated alias of `--verify`.
   - `-S`: (Optional) specifies the cluster of the source disk. Default value: `disk`.
   - `-D`: (Optional) specifies the cluster of the destination disk. Default value: `disk`.
- Examples:

```bash
# Copy the file system on the nvme1n1 disk to the nvme2n1 disk by using 8 I/O workers.
$ sudo pfs fscp -w 8 nvme1n1 nvme2n1
```

### chunk

- Description: This command is used to back up the chunks whose IDs are within the [-c, -e) interval on a disk to standard output, or to restore them from standard input.
   - In backup mode, the command writes, for each chunk, a header, the list of blocks that are in use, and the data of these blocks. To find the blocks that are in use, it keeps a cache file at `/var/run/pfs/pbd<pbdname>.metacache`.
   - In restore mode, the command reads the same chunks, in the same order, from standard input and writes them to the disk. It refuses to restore a chunk that is already formatted unless you configure the `-f` option. When it restores Chunk 0, it also clears the RW lease records of the source's hosts (see [Copying a filesystem with `fscp` or chunk restore](rw-lease.md#copying-a-filesystem-with-fscp-or-chunk-restore)). No host may have the disk mounted while the command runs.
- Options:
   - `-m`: specifies the mode. The value `backup` specifies to back up chunks. The value `restore` specifies to restore chunks.
   - `-c`: specifies the ID of the first chunk that you want to back up or restore.
   - `-e`: (Optional) specifies the ID of the chunk after the last chunk that you want to back up or restore. Default value: the value of `-c` plus 1, which processes only one chunk.
   - `-f`: (Optional) enables forced backup or restore. In backup mode, the command backs up chunks in which no blocks are in use, such as chunks that are not formatted. In restore mode, the command overwrites chunks that are already formatted.
- Examples:

```bash
# Back up Chunk 0 to Chunk 2 of the nvme1n1 disk to a file.
$ sudo pfs -C disk chunk -m backup -c 0 -e 3 nvme1n1 > /var/tmp/nvme1n1.bak

# Restore the backup to the nvme2n1 disk.
$ sudo pfs -C disk chunk -m restore -c 0 -e 3 nvme2n1 < /var/tmp/nvme1n1.bak
```

## File and Directory Commands

### Overview

This section describes the commands that are used to manage the files and directories on a disk.

### Syntax

```bash
pfs [-H hostid] [-C|--cluster=clustername] [-t pfsd_timeout] <command> [options] pbdpaths
```

- `-H hostid`: (Optional) specifies the host ID to mount the disk with. The ID of each host in a PFS cluster must be unique. Default value: 0, which is replaced with the maximum host ID that is allowed for the disk (the `-u` value of `mkfs`). Valid values: 0 to 127; a value of 128 or more is rejected, so hosts 128 to 254 cannot be selected with this option, although `mkfs -u` accepts up to 254. A value above the maximum host ID that is allowed for the disk makes the mount fail with `EINVAL`.
- `-C|--cluster=clustername`: (Optional) specifies the storage backend. Default value: `disk`, the only one that is implemented.
- `-t pfsd_timeout`: (Optional) specifies the timeout in seconds for connecting to `pfsdaemon`. Default value: 2.
- `command`: specifies the command that you want to run.
- `options`: (Optional) specifies an array of options that you want to configure in the command.
- `pbdpaths`: specifies one or more files or directories that you want to manage, depending on the command. A path on a disk must be in the `/pbdname/path` format; `cp` also accepts paths in the local file system.

For all options that are given before the command name, see [`pfs` command-line options](configuration.md#pfs-command-line-options).

### Commands Supported by Files and Directories

#### Overview

| Command | Description | Option |
| --- | --- | --- |
| stat | Queries the properties of a file on a disk | None. |
| rm | Deletes a file or a directory from a disk, or all entries of a directory that match a pattern. | `-r`: deletes the directory that you specify.<br>`-w`: treats the last component of the path as a wildcard pattern. |
| rename | Renames a file or a directory on a disk. | None. |
| du | Queries the amount of storage space that is occupied by a file or a directory on a disk. | `-a`: also lists files, not only directories.<br>`-d`: specifies the number of directory levels whose occupied storage space you want to query. |
| cp | Copies a file or a directory on a disk, between a disk and the local file system, or between disks. | `-r`: specifies the directory that you want to copy.<br>`-f`: overwrites an existing file.<br>`-S`, `-D`: specify the source and destination clusters for a copy between disks.<br>`-s`, `-d`: specify the source and destination host IDs for a copy between disks. |

#### stat

- Description: This command is used to query the properties of a file on a disk.
- Options: None.
- Examples:

```bash
# Query the properties of the /mydir/myfile file on the nvme1n1 disk.
$ sudo pfs -C disk stat /nvme1n1/mydir/myfile
  file: /nvme1n1/mydir/myfile
  size: 104857600      	blocks: 8192
device: pbd-0		inode: 2105 links: 1
access: 0, Thu Jan  1 08:00:00 1970
modify: 1532953314, Mon Jul 30 20:21:54 2018
change: 1532953314, Mon Jul 30 20:21:54 2018

# size: indicates the size of the file. Unit: bytes.
#blocks: indicates the number of blocks that are occupied by the file. The size of each block is 512 bytes.
#device: pbd- followed by the disk name read as a number. For disk names that do not start with a digit, such as nvme1n1, the value is pbd-0.
#inode: indicates the serial number of the inode of the file.
#links: indicates the number of links to the file. In most cases, the value of this parameter is 1. Symbolic links and hard links are not supported.
#access: indicates the most recent point in time at which the file is accessed. This parameter is not supported.
#modify: indicates the most recent point in time at which the file is modified.
#change: indicates the most recent point in time at which the file or its properties are modified.
```

#### rm

- Description: This command is used to delete a file or a directory from a disk. If you want to delete a directory, you must configure the `-r` option in this command. The command takes one path. The `.pfs-paxos` and `.pfs-journal` files and the root directory of the disk cannot be deleted.
- Options:
   - `-r`: (Optional) deletes the directory that you specify, with everything in it.
   - `-w`: (Optional) treats the last component of the path as a shell wildcard pattern and deletes every entry of the parent directory that matches it. Quote the path so that the local shell does not expand the pattern. Directories that match are deleted only with `-r`. If a matching entry cannot be deleted, for example a directory without `-r`, the command reports it, goes on with the remaining entries, and fails at the end. The `.pfs-paxos` and `.pfs-journal` files are skipped without a message even if they match the pattern.
- Examples:

```bash
# Delete the mydir directory from the nvme1n1 disk.
$ sudo pfs -C disk rm -r /nvme1n1/mydir

# Delete the myfile file from the nvme1n1 disk.
$ sudo pfs -C disk rm /nvme1n1/myfile

# Delete all files whose names end in .log from the mydir directory of the nvme1n1 disk.
$ sudo pfs -C disk rm -w '/nvme1n1/mydir/*.log'
```

#### rename

- Description: This command is used to rename a file or a directory on a disk. You can also use this command to move a file to a different directory.
   - If the new file name is the same as the name of an existing file, the system deletes the existing file.
   - If the new directory name is the same as the name of an existing directory, the system replaces the existing directory if it is empty, and returns a failure message if it is not empty.
- Options: None.
- Examples:

```bash
# Rename a file.
$ sudo pfs -C disk rename /nvme1n1/myfile /nvme1n1/myfile2

# Rename a directory.
$ sudo pfs -C disk rename /nvme1n1/mydir /nvme1n1/other_dir/mydir2
```

#### du

- Description: This command is used to query the amount of storage space that is occupied by a file or a directory on a disk.
- Options:
   - `-a`: (Optional) also lists the files in each directory. By default, only directories are listed, and a file only if it is the path that you specify.
   - `-d`: (Optional) specifies the number of directory levels below the path that you specify whose occupied storage space you want to query. The value 0 shows only the path itself. By default, all levels are shown.
- Examples:

```bash
# Query the amount of storage space that is occupied by the .pfs-journal file on the nvme1n1 disk.
$ sudo pfs -C disk du /nvme1n1/.pfs-journal
1048576	/nvme1n1/.pfs-journal
# Unit: KB.

# Query the amount of storage space that is occupied by the first two levels of directories in the home directory of the nvme1n1 disk.
$ sudo pfs -C disk du -d 2 /nvme1n1/home
23617536	/nvme1n1/home/mysql/data3000
23617536	/nvme1n1/home/mysql
23617536	/nvme1n1/home
# Unit: KB.
```

#### cp

- Description: This command is used to copy a file or a directory.
   - Without `-S` and `-D`, both paths can be on the same disk, or one path can be on a disk and the other on the local file system. A path is on a disk if it starts with the disk name, such as `/nvme1n1/`. The command mounts that disk itself, in the cluster given with `-S` or `-D` if exactly one of them is given, and in the default cluster `disk` otherwise. The global `-C` option is ignored.
   - With both `-S` and `-D`, the command copies between two disks, which can be in different clusters. It mounts the destination disk read-write and the source disk read-only.
   - If the destination is an existing directory, the source is copied into it.
- Options:
   - `-r`: (Optional) copies a directory with its files and subdirectories, except hidden ones: entries whose names start with `.` are skipped at every level. Implies `-f`.
   - `-f`: (Optional) overwrites an existing destination file. Without this option, the command fails if the destination path is an existing file. If the destination is an existing directory, a file of the same name in it is overwritten even without this option.
   - `-S`: (Optional) specifies the cluster of the source disk for a copy between disks.
   - `-D`: (Optional) specifies the cluster of the destination disk for a copy between disks.
   - `-s`: (Optional) specifies the host ID with which to mount the source disk for a copy between disks. By default, the maximum host ID allowed for that disk is used.
   - `-d`: (Optional) specifies the host ID with which to mount the destination disk for a copy between disks. By default, the maximum host ID allowed for that disk is used.
- Examples:

```bash
# Copy a file from the local file system to the nvme1n1 disk.
$ sudo pfs -C disk cp /var/tmp/myfile /nvme1n1/mydir/myfile

# Copy the mydir directory on the nvme1n1 disk to the local file system.
$ sudo pfs -C disk cp -r /nvme1n1/mydir /var/tmp/mydir

# Copy the mydir directory from the nvme1n1 disk to the nvme2n1 disk.
$ sudo pfs cp -S disk -D disk -r /nvme1n1/mydir /nvme2n1/mydir
```

### Commands Supported by Files

#### Overview

| Command | Description | Option | Remarks |
| --- | --- | --- | --- |
| touch | Creates a file. | None. | None. |
| write | Writes data to a file. | `-o`: specifies the offset at which the system starts to write data to the file.<br>`-l`: specifies the number of bytes that you want to write to the file. | This command writes the data that is read from standard input streams. |
| read | Reads data from a file. | `-o`: specifies the offset at which the system starts to read data from the file.<br>`-l`: specifies the number of bytes that you want to read from the file. | None. |
| truncate | Resizes a file. | `-l`: specifies the new size of the file. | No physical blocks are assigned to the file until data is written to fill the increased size of the file. |
| fallocate | Allocates a specified amount of storage space to a file. | `-o`: specifies the offset of the file.<br>`-l`: specifies the amount of storage space that you want to allocate to the file. | New physical blocks are allocated to the file. |
| map | Queries the index table of the blocks that store the data of a file. | `-o`: specifies the offset of the file. | None. |
| tail | Prints the data that is appended to a file. | None. | The command runs until it is interrupted. |

#### touch

- Description: This command is used to create a file on a disk. If the file already exists, the command leaves it unchanged and succeeds.
- Options: None.
- Examples:

```bash
# Create a file named myfile in the mydir directory of the nvme1n1 disk.
$ sudo pfs -C disk touch /nvme1n1/mydir/myfile
```

#### write

- Description: This command is used to write the data that is read from standard input streams to a file. You can specify the offset at which the system starts to write data and the number of bytes that you want to write to the file.
   - If you do not specify an offset, the system starts at the header of the file to write data.
   - If you specify an offset but do not specify the number of bytes that you want to write, the system starts at the specified offset to write all data that is read from standard input streams.
   - If you do not specify an offset or the number of bytes that you want to write, the system starts at the header of the file to write all data that is read from standard input streams.
- Options:
   - `-o`: (Optional) specifies the offset at which the system starts to write data to the file. Default value: 0.
   - `-l`: (Optional) specifies the number of bytes that you want to write to the file. If you do not configure this option, the system writes all data that is read from standard input streams to the file.
- Examples:

```bash
# Write three bytes starting at an offset of 2. In this example, 012 is written to the file that you specify.
$ echo "012345" | sudo pfs -C disk write -o 2 -l 3 /nvme1n1/mydir/myfile
```

#### read

- Description: This command is used to read data from a file. You can specify the offset from which the system starts to read data and the number of bytes that you want to read from the file.
   - If you do not specify an offset, the system starts at the header of the file to read data.
   - If you specify an offset but do not specify the number of bytes that you want to read, the system reads data starting at the offset to the end of the file.
   - If you do not specify an offset or the number of bytes that you want to read, the system reads all data of the file.
- Options:
   - `-o`: (Optional) specifies the offset at which the system starts to read data from the file. Default value: 0.
   - `-l`: (Optional) specifies the number of bytes that you want to read from the file.
- Examples:

```bash
# Read 10 bytes starting at an offset of 2.
$ sudo pfs -C disk read -o 2 -l 10 /nvme1n1/mydir/myfile

```

#### truncate

- Description: This command is used to resize a file. After you resize a file, no new physical blocks are assigned to the file until data is written to fill the increased size of the file.
- Options:
   - `-l`: specifies the new size of the file.
- Examples:

```bash
# Change the size of the myfile file to 100 MB.
$ sudo pfs -C disk truncate -l 104857600 /nvme1n1/mydir/myfile
```

#### fallocate

- Description: This command is used to allocate a specified amount of storage space to a file. You can specify the offset of the file. After this command is successfully run, the size of the file may change.
   - If the sum of the offset and the allocated storage space is less than or equal to the original size of the file, the size of the file remains unchanged.
   - If the sum of the offset and the allocated storage space is greater than the original size of the file, the size of the file changes to the new file that you specify.
- Options:
   - `-o`: (Optional) specifies the offset of the file. Default value: 0.
   - `-l`: specifies the amount of storage space that you want to allocate to the file.
- Examples:

```bash
# Allocate 100 bytes of storage space starting at an offset of 4 to the myfile file. After this command is successfully run, the size of the file changes to 104 bytes.
$ sudo pfs -C disk fallocate -o 4 -l 100 /nvme1n1/mydir/myfile

$ sudo pfs -C disk stat /nvme1n1/mydir/myfile
  file: /nvme1n1/mydir/myfile
  size: 104            	blocks: 8192
device: pbd-0		inode: 2105 links: 1
access: 0, Thu Jan  1 08:00:00 1970
modify: 1532953314, Mon Jul 30 20:21:54 2018
change: 1532953314, Mon Jul 30 20:21:54 2018
```

#### map

- Description: This command is used to query the index table of the blocks that store the data of a file: for each block of the file, where it is stored on the disk.
- Options:
   - `-o`: (Optional) specifies an offset in the file. The command shows only the block that contains this offset. By default, all blocks of the file are shown.
- Output fields:
   - `blkidx`: index of the block in the file.
   - `offset`: offset in the file, in bytes: the start of the block, or with `-o` the offset that you specify.
   - `btno`: block tag number. The value 0 indicates a hole in the file.
   - `btholeoff`: offset in the block at which its unwritten part starts. The value 2147483647 indicates that the whole block holds data.
   - `blkno`: block number on the disk.
   - `chunk`: number of the chunk that stores the block, starting from 0.
   - `bda`: absolute address of `offset` on the disk, in bytes: `blkno` × block size, plus the position of `offset` in its block.
   - `cka`: the same address relative to the start of the chunk, in bytes: `bda` − `chunk` × chunk size.
- Examples:

```bash
# Show where all blocks of the myfile file on the nvme1n1 disk are stored.
$ sudo pfs -C disk map /nvme1n1/mydir/myfile
filesize(B): 104857600	blksize(B): 4194304
------------------
blkidx		offset		btno		btholeoff		blkno		chunk		bda		cka
0       	0       	8244    	2147483647		5172    	2       	21692940288	218103808
1       	4194304 	0       	0       		0       	0       	0       	0
...

# Show where the block that contains offset 8388608 of the myfile file is stored.
$ sudo pfs -C disk map -o 8388608 /nvme1n1/mydir/myfile
filesize(B): 104857600	blksize(B): 4194304
------------------
blkidx		offset		btno		btholeoff		blkno		chunk		bda		cka
2       	8388608 	0       	0       		0       	0       	0       	0
# The block is a hole in the file: no data has been written to it, so it has no block tag.
```

#### tail

- Description: This command is used to print the data that is appended to a file. The command does not print the existing data of the file. It checks the size of the file every second and prints the new data, until you interrupt it.
- Options: None. The `-f` and `-n` options are accepted but ignored.
- Examples:

```bash
# Print the data that is appended to the test.log file on the nvme1n1 disk.
$ sudo pfs -C disk tail /nvme1n1/test.log
```

### Commands Supported by Directories

#### Overview

| Command | Description | Option | Remarks |
| --- | --- | --- | --- |
| mkdir | Creates a directory on a disk. | `-p`: creates a parent directory for the directory that you want to create if the directory does not have a parent directory. | None. |
| ls | Queries the files and subdirectories in a directory of a disk. | None. | None. |
| tree | Queries the directory tree for a directory of a disk. | `-v`: queries the details about all directories in the directory tree for the directory. | None. |
| rmdir | Deletes an empty directory from a disk. | None. | The directory can be deleted only when it is empty. |

#### mkdir

- Description: This command is used to create a directory on a disk. The command takes one path.
- Options:
   - `-p`: creates a parent directory for the directory that you want to create if the directory does not have a parent directory.
- Examples:

```bash
# Create a directory named mydir2 on the nvme1n1 disk.
$ sudo pfs -C disk mkdir /nvme1n1/mydir2

# Create a directory named mydir3 on the nvme1n1 disk. Also, specify to create a parent directory named mydir2 for the mydir3 directory if the mydir3 directory does not have a parent directory.
$ sudo pfs -C disk mkdir -p /nvme1n1/mydir2/mydir3
```

#### ls

- Description: This command is used to query the files and subdirectories in a directory of a disk.
- Options: None.
- Examples:

```bash
# Query the files and subdirectories in the root directory of the nvme1n1 disk.
$ sudo pfs -C disk ls /nvme1n1/
  File  1     4194304           Wed Jul 11 00:04:55 2018  .pfs-paxos
  File  1     1073741824        Wed Jul 11 00:04:55 2018  .pfs-journal
   Dir  1     128               Wed Jul 11 00:04:55 2018  home
  File  1     17547574          Mon Jul 30 17:42:19 2018  test.log
   Dir  1     0                 Mon Jul 30 17:43:48 2018  dir1
   Dir  1     256               Mon Jul 30 20:19:38 2018  mydir
total 2146304 (unit: 512Bytes)
# The total parameter indicates the number of blocks that are occupied by the regular files in the directory, .pfs-paxos and .pfs-journal included, but not by the files in its subdirectories. Unit: 512 bytes.
```

#### tree

- Description: This command is used to query the directory tree for a directory of a disk.
- Options:
   - `-v`: (Optional) queries the details about all directories in the directory tree for the directory that you specify. By default, this option is disabled.
- Examples:

```bash
# Query the directory tree for the root directory of the nvme1n1 disk.
$ sudo pfs -C disk tree /nvme1n1/
|-.pfs-paxos
|-.pfs-journal
|-test_write_normal_f_1
|-test_rmdir_file_1
|-test_rmdir_not_empty
 |-file_0
 |-file_1
 |-file_2
 |-file_3
 |-file_4
|-truncate_test_f_3
|-test_truncate_dir
|-truncate_test_f_2
|-truncate_test_f_1
|-rename_test_f2_new
|-rename_test_f3
|-rename_test_dir3
|-rename_test_f1_new

3 directories, 15 files
```

#### rmdir

- Description: This command is used to delete an empty directory from a disk. If the directory that you specify is not empty, the system returns a failure message.
- Options: None.
- Examples:

```bash
# Delete the mydir2 directory from the nvme1n1 disk.
$ sudo pfs -C disk rmdir /nvme1n1/mydir2
```
