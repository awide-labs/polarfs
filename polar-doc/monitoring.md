# Monitoring and Logging

## pfsadm

`pfsadm` is the command-line client of the admin socket that every running
`pfsdaemon` opens at `/var/run/pfs/pfsadm-<pbdname>.sock`. It shows
statistics and internal state and changes options at runtime. It is a
Python 3 script installed as `/usr/local/bin/pfsadm`.

Most commands take the disk name; `read` and `du` take a path on the disk
instead.

| Command | What it does |
|---|---|
| `config -l\|-s\|-r <pbd> [name value]` | List, set or reload file system options, see [Changing options at runtime](configuration.md#changing-options-at-runtime) |
| `mountstat <pbd>` | I/O statistics per file type and operation; needs `mountstat_enable=1` |
| `iostat <pbd>` | Block device I/O statistics; needs `devstat_enable=1` |
| `lsof <pbd> [-f fd]` | Open files |
| `memstat <pbd>` | Memory usage of the daemon |
| `namecache <pbd> [-t type]` | Name cache: `1` performance data, `2` the hash table, `3` the directory entry hash table |
| `namecachestat <pbd>` | Name cache counters |
| `info <pbd> [-d depth]` | File system metadata, as seen by the daemon |
| `du <path> [-d depth] [-a]` | Space used by a directory, as seen by the daemon |
| `read <path> [-o offset] [-l length]` | Read a file through the daemon |
| `trace -l\|-s <pbd> <file> [line] [enable]` | List or switch individual trace points, see [Daemon log](#daemon-log) |

`mountstat` and `iostat` repeat every second until interrupted; `-c` sets
the number of runs and `-w` the interval in seconds.

### Collecting I/O statistics

Statistics collection is off by default because it costs some performance.
Turn it on at runtime, look at the numbers, and turn it off again:

```bash
sudo pfsadm config -s nvme1n1 mountstat_enable 1
sudo pfsadm mountstat nvme1n1 -c 1
sudo pfsadm config -s nvme1n1 mountstat_enable 0
```

Example output, shortened:

```
File_type: pfs_paxos
Date            File_type       Operation       Ops        Latency(us) Io_size(bytes)
Jan 14 18:25:28 pfs_paxos       dev_read        1          196.00      4096.00
Jan 14 18:25:28 pfs_paxos       pread           1          202.00      4096.00

File_type: others
Date            File_type       Operation       Ops        Latency(us) Io_size(bytes)
Jan 14 18:25:28 others          dev_read        2          81.00       4096.00
Jan 14 18:25:28 others          pread           2          96.00       32.00
Jan 14 18:25:28 others          open            2          7.00        0.00

Summarize
Date            File_type       Operation       Ops        Latency(us) Io_size(bytes)
Jan 14 18:25:28 all             open            2          7.00        N/A
Jan 14 18:25:28 all             read+pread      1          201.00      N/A
Jan 14 18:25:28 all             mount_sync      1          240.00      N/A
Jan 14 18:25:28 all             journal_poll    1          210.00      N/A
Jan 14 18:25:28 all             dev_read        3          119.33      N/A
Jan 14 18:25:28 all             pfs_threads     20         N/A         N/A
Jan 14 18:25:28 all             pfs_act_threads 6          N/A         N/A
```

On a read-only mount, a worker can submit a page read and a journal
poll together. For these reads, `mount_sync` includes the overlapping
wait for the page. Adding `mount_sync` and `dev_read` latencies would
count part of that time twice.

On a replica, `journal_poll` measures elapsed time from the start of
the journal check through header verification and any journal scan.
The log thread can submit the next header read before applying the
previous poll's entries. In that case, `journal_poll` and
`journal_replay` include some of the same time.

`iostat` works the same way with `devstat_enable`.

## Logs

PolarFS messages end up in three places:

| Log | Path | Written by | Verbosity |
|---|---|---|---|
| Daemon log | `/var/log/pfsd-<pbdname>/pfsd.log` | `pfsdaemon` | `trace_plevel`, changeable at runtime |
| Tool log | `/var/log/pfs-<pbdname>.log` | the `pfs` tool | fixed |
| Application's standard error | wherever the application sends it | libpfsd in the application, such as the database | fixed |

Look at the daemon log first: everything that happens inside the file system
is logged there, including the work the daemon does for its clients.

### Daemon log

`pfsdaemon` logs to `/var/log/pfsd-<pbdname>/pfsd.log`, for example
`/var/log/pfsd-nvme1n1/pfsd.log`. The file is rotated at 100 MB with 10 files
kept. Location, rotation and message format are set in the logger
configuration, `/usr/local/polarstore/pfsd/conf/pfsd_logger.conf`.

Verbosity is the `trace_plevel` option in `/etc/polarfs.conf`: 1 error, 2
warning, 3 info (the default), 4 debug, 5 verbose; 0 turns logging off.
Change it on a running daemon without a restart:

```bash
sudo pfsadm config -s nvme1n1 trace_plevel 4
```

Some debug messages are individual trace points that can be switched on
without raising the level for everything. List them:

```bash
sudo pfsadm trace -l nvme1n1 '*'
```

Then enable the trace points of one source file, passing the file name
exactly as the list shows it (`0` for the line means all lines in the file,
`1` enables and `0` disables):

```bash
sudo pfsadm trace -s nvme1n1 <file> 0 1
```

### Tool log

The `pfs` tool writes to `/var/log/pfs-<pbdname>.log`, separately from the
daemon log.

> [!WARNING]
> The location and the verbosity of the tool log are fixed. `trace_plevel`
> doesn't apply to it, and `pfsadm` can't change it: every `pfs` invocation
> is a separate process that goes through the daemon and doesn't read the
> configuration file. Every `pfs` command appends its informational messages
> to this file, and nothing rotates it, so on a host where `pfs` runs
> regularly, set up log rotation for it, for example with logrotate.

`pfs` commands that open the block device themselves (see
[`pfs` command-line options](configuration.md#pfs-command-line-options)) do
read `/etc/polarfs.conf`, so `trace_plevel` applies to most of their output;
they still write it to the tool log.

The reasons are explained in
[Logging and Tracing internals](internals/logging.md#why-trace_plevel-never-reaches-libpfsd-clients).

### Applications

libpfsd, the client library, writes its messages to the application's
standard error. For a database, they end up in the database server log.

## Statistical counters

The source code defines about 150 statistical counters, but none of them
can be observed: the code that would record them is compiled out, and some
of them are not incremented anywhere. This also applies to the counter of
unaligned writes that cause a read-modify-write. The statistics that work
are the ones `pfsadm mountstat` and `pfsadm iostat` show. See
[Logging and Tracing internals](internals/logging.md#trace-counters-srctrace)
for details.
