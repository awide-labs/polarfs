# Configuration

PolarFS has two independent sets of settings:

- **File system options**, integer settings read from `/etc/polarfs.conf`.
  They can be listed and changed on a running daemon with `pfsadm`.
- **Command-line options** of `pfsdaemon` and of the `pfs` tool, given when
  the program starts.

## The configuration file

`/etc/polarfs.conf` is installed with every option at its default value. It
uses an INI-like syntax:

```ini
[common]
paxos_lease_duration=30                 #paxos_lease_duration > 0, second; same on all hosts
trace_plevel=3                          #trace_plevel must be 1,2,3,4,5
```

- `key=value` lines; `#` starts a comment, also after a value.
- Section headers in square brackets are allowed but have no effect: every
  `key=value` line in the file is applied, whatever section it is in.
- Unknown keys are ignored with a message in the log.
- If the file is missing, all options keep their built-in defaults.

The file is read when a process mounts a disk. To use a different file, set
the `PFS_CONFIG_PATH` environment variable for that process; this only
affects the initial load, not [reloads](#changing-options-at-runtime).

Options apply to the whole process: all disks mounted by one `pfsdaemon`
share one set of values.

Only processes that open the block device themselves read the file:
`pfsdaemon`, and the `pfs` subcommands that bypass the daemon. Clients that
go through the daemon, such as the database and most `pfs` commands, are
served by the daemon with the daemon's settings. One consequence is that the
file can't change the verbosity of the `pfs` tool's own log; see
[Tool log](monitoring.md#tool-log).

## Changing options at runtime

`pfsadm` changes options on a running daemon without a restart. Each command
takes the disk name to find the daemon.

List all options with their current and default values:

```bash
sudo pfsadm config -l nvme1n1
```

The output has three columns: name, current value, default value.

Set one option:

```bash
sudo pfsadm config -s nvme1n1 trace_plevel 4
```

The daemon validates the value and replies `succeeded`, or describes the
problem (unknown option, invalid value). Two options can't be changed at
runtime: `loadthread_count` and `file_max_nfd`. For them, the reply is
`should restart to take effect!` and the value stays unchanged.

Reload the configuration file after editing it:

```bash
sudo pfsadm config -r nvme1n1
```

The reply lists the result for each key; unknown keys are reported as `n/a`
and don't stop the rest of the file from being applied. A reload always
reads `/etc/polarfs.conf`, regardless of `PFS_CONFIG_PATH`. There is no
automatic reload: the daemon doesn't watch the file and ignores `SIGHUP`.

Changes made with `pfsadm` are not written to the file, so they are lost
when the daemon restarts. To make a change permanent, edit the file and
reload it.

To try sixteen [replica poll groups](architecture.md#how-read-only-hosts-follow-the-writer)
while keeping the daemon's IPC queue count unchanged, run

```bash
sudo pfsadm config -s nvme1n1 wakeup_concurrency 16
```

New reads and metadata calls use the new grouping immediately. Readers
already in a group finish there. Set `8` to restore the default. Smaller values
let more readers share a reply. Larger values spread wakeups across more
workers and can increase log thread work. The option does not limit
concurrent reads or change the journal checks.

## Available options

Defaults are the built-in values; the installed `/etc/polarfs.conf` sets the
same values. Boolean options take `0` (off) or `1` (on).

| Option | Default | Description |
|---|---|---|
| **Mount** | | |
| `discard_interval` | 5 | Seconds between runs of the block discard thread |
| `discard_period` | 100 | Seconds the discard thread waits before it retries a discard batch that an earlier mount left unfinished |
| `discard_ninp` | 500 | Maximum number of blocks discarded per run |
| `poll_interval` | 1 | Seconds between metadata polls on read-only mounts |
| `wakeup_concurrency` | 8 | Wakeup groups per mount for replica reads and metadata calls (1–256). Independent of the IPC queue count (`-q`) |
| `readtx_skip_sync` | 1 | Skip sync on read transactions |
| `inodetree_lru_size` | 65536 | Size of the inode tree LRU |
| **Block device** | | |
| `devstat_enable` | 0 | Count block device operations for `pfsadm iostat` |
| `diskdev_trim_enable` | 1 | Discard (TRIM) freed space on the device with `ioctl(BLKDISCARD)` |
| `diskdev_flush_enable` | 1 | Flush the device write cache on `fsync`, see [Durability](architecture.md#durability) |
| `disk_iodepth` | 65536 | libaio queue depth |
| `disk_batch_submit_thold` | 64 | Batch submit threshold for device I/O |
| `disk_wait_min_nr` | 1 | Minimum number of completed I/O events before `io_getevents` returns |
| `disk_wait_timeout_us` | 200 | `io_getevents` timeout in microseconds |
| **Name cache** | | |
| `nc_enable` | 1 | File and directory name cache |
| `nc_max` | 32768 | Name cache hash table size; changing it at runtime rehashes the table |
| `nc_lru_window` | 100000 | Name cache LRU window |
| `nc_max_bucket_len` | 200 | Longest hash chain before the table is rehashed |
| **Metadata journal** | | |
| `trimgroup_nsect_threshold` | 32768 | Trim the journal when this many metadata sectors have changed |
| `trimgroup_ntx_threshold` | 20000 | Trim the journal after this many transactions (soft limit) |
| `trimgroup_ntx_threshold_hard` | 39999 | Trim the journal after this many transactions (hard limit) |
| `log_trim_interval` | 10 | Seconds between journal trim checks |
| `trimgroup_nsects_swapinmax` | 2562 | Maximum sectors read in per trim |
| `log_skip_journal_probe` | 1 | Read the header directly when polling. Set to 0 to probe the journal first and skip the header read if no entries were appended. |
| **RW lease** | | |
| `log_paxos_lease` | 1 | Seconds between lease renewals by the RW host; must be well below `paxos_lease_duration` |
| `paxos_lease_duration` | 30 | Seconds after its last lease write at which an RW host that failed to renew stops itself. Must be the same on every host, see [deployment requirements](rw-lease.md#deployment-requirements) |
| `paxos_clock_skew_max` | 2 | Maximum difference between the hosts' clocks in seconds. Other hosts consider a lease live until it is `paxos_lease_duration` + `paxos_clock_skew_max` + 1 seconds old |
| `paxos_watchdog_enable` | 0 | Use `/dev/watchdog` as a last-resort reboot, see [RW lease configuration](rw-lease.md#configuration) |
| **Files and space** | | |
| `loadthread_count` | 8 | Threads that load chunk metadata in parallel at mount; restart only |
| `file_max_nfd` | 204800 | Maximum number of open files; restart only |
| `file_shrink_size` | 10737418240 | A truncate that removes more than this many bytes is done in steps of this size (at most 10 GiB) |
| `du_nblk_limit` | 1 | Block limit for `du` operations |
| **Statistics and logging** | | |
| `mountstat_enable` | 0 | Collect per-file-type I/O statistics for `pfsadm mountstat` |
| `trace_plevel` | 3 | Daemon log verbosity: 0 off, 1 error, 2 warning, 3 info, 4 debug, 5 verbose. See [Daemon log](monitoring.md#daemon-log) |

## `pfsdaemon` command-line options

`start_pfsd.sh` passes its arguments to `pfsdaemon` and adds `-c` with the
installed logger configuration.

| Option | Default | Description |
|---|---|---|
| `-p` | | Disk to serve, such as `nvme1n1`. Required |
| `-w` | `32` | Number of worker threads, 1 to 10240 |
| `-q` | `0` | Number of request queues. `0` or less means one per CPU. The value is capped at the number of workers and at 256; capping is logged |
| `-c` | `./pfsd_logger.conf` | Logger configuration file, which sets the log location, rotation and format |
| `-f` | | Run in the foreground |
| `-d` | | Run as a background daemon; this is the default |
| `-e` | `0` | Server ID, an arbitrary number meant to tell daemons apart in trace output. It only appears in one startup message, see [logging internals](internals/logging.md#trace-counters-srctrace) |

Workers are assigned to queues round-robin. See [Client–daemon communication](architecture.md#client-daemon-communication)
for what queues and workers do.

## `pfs` command-line options

These options apply to every `pfs` command and go **before** the command
name, for example `pfs -C disk -H 1 ls /nvme1n1/`. Options after the command
name belong to the command; see the [`pfs` Tool Reference](tools.md).

| Option | Default | Description |
|---|---|---|
| `-C`, `--cluster` | `disk` | Storage backend. Only `disk` is implemented |
| `-H`, `--hostid` | `0` | Host ID to mount with, below 128. `0` means the disk's maximum host ID. See [Host IDs](usage.md#host-ids) |
| `-E`, `--enable_pfsd` | `1` | `1` sends file operations through `pfsdaemon`; `0` makes the command open the block device itself |
| `-t` | `2` | Timeout in seconds for connecting to `pfsdaemon` |
| `-h`, `--help` | | Print usage and the list of commands |

Most commands go through the daemon, so `pfsdaemon` must be running for the
disk. Some always open the block device directly and work without a daemon:
`mkfs`, `growfs`, `info`, `dumpfs`, `dumple`, `usedinfo`, `lease`, `du`,
`map`, `cp`, `flushlog`, `fstrim`, `fscp` and `chunk`. With `-E 0`, the
others do too.
