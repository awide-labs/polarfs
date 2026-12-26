# PolarFS replica read sweep

The executable links the production static libpfs and fastcrc32 libraries.
It runs random aligned 8 KiB `pfs_pread` calls by default, or sequential
scans with `--scan-kib`. Add `--reads-per-seek` to interleave reads with
file size checks, or use `--metadata` for size checks alone. All clients
use one fully written file. Each client is a thread with one outstanding call.
The results measure libpfs throughput and exclude PostgreSQL and pfsd IPC.

## Build

The [normal build](../../Readme.md#compile) produces
`bin/pfs_replica_bench` alongside the test binaries. From the source root,
run

```sh
./autobuild.sh
./bin/pfs_replica_bench --help
```

You can copy the binary to a compatible host with libaio and the standard
C/C++ runtime libraries. On x86-64 the build targets x86-64-v3.

## Run

Use an idle **already formatted PolarFS test volume** with room for the
file. Replace `<pbd>` with the volume name without the `/dev/` prefix.
The disk backend uses direct I/O.
PolarFS needs device access and its usual host paths including
`/var/run/pfs` and `/var/log`. The process needs enough threads and Linux
AIO capacity for the largest client count. Each client uses 16 AIO events.

```sh
./bin/pfs_replica_bench '<pbd>' --size-mib 4096 \
  --clients 1,2,4,8,16,32,64,96,128,256,512,704 \
  --groups 1,4,8,16,32,64 \
  --warmup 2 --seconds 10 --repeats 2 > sweep.csv
```

The program takes a normal writer lease for setup, creates a unique file
with exclusive create, writes every page, flushes and unmounts. All timed
reads run on a read-only mount. It remounts writable to remove its file
afterward. It never formats the device or forces the lease. A live primary
can prevent setup or cleanup. If interrupted with SIGINT or SIGTERM, it
attempts cleanup. A hard kill or failed cleanup may leave the file named
in the progress log.

For repeated runs, add `--keep` to the initial run. To benchmark from a
replica, pass the exact path printed by that run to `--reuse`. This mode
only mounts read-only and leaves the file in place. Use a file generated
by this benchmark because every read checks offset markers at both ends.

```sh
./bin/pfs_replica_bench '<pbd>' --reuse '/<pbd>/replica-bench-PID-ID' \
  --clients 64,704 --groups 8,16,32 > replica.csv
```

## Reads with occasional size checks

Use `--reads-per-seek 0,1000,100,10` to run a control with reads alone,
then one `pfs_lseek(fd, 0, SEEK_END)` per 1,000, 100 and 10 completed
`pfs_pread` calls. Each client uses its own descriptor for both operations,
including in the control. Clients start at independently chosen positions
in the cycle. A seek leaves the random page sequence and sequential scan
position unchanged. Each seek must return the expected file size.

```sh
./bin/pfs_replica_bench '<pbd>' --size-mib 4096 \
  --reads-per-seek 0,1000,100,10 --clients 1,64,256,704 --groups 8 \
  --warmup 2 --seconds 10 > read-seek.csv
```

Choose the ratio using the calls that reach the filesystem after database
cache hits. The example explores a range of ratios. To model scans, add
`--scan-kib N`. Each scan request counts as one read regardless of size.

Compare `reads_s` and `p99_us` with the zero row at the same client and group
counts. These columns and `MiB_s` cover only reads. `ops_s` counts both calls.
`seeks`, `seeks_s` and `seek_*_us` describe size checks separately. Seek
latencies are empty if no seek finished during measurement. Check the
sample count before interpreting percentiles for rare seeks.

## File size checks

Use `--metadata lseek` for `pfs_lseek(fd, 0, SEEK_END)`, `--metadata fstat`
for `pfs_fstat`, or `--metadata mixed` to alternate between the two.
Each client opens its own descriptor before timing starts because
`lseek` locks the descriptor exclusively. All clients check the size of
the same file. A size mismatch or failed call stops the sweep.

```sh
./bin/pfs_replica_bench '<pbd>' --size-mib 4 \
  --metadata lseek --clients 1,64,256,704 --groups 4,8,16 \
  --warmup 2 --seconds 10 --repeats 2 > lseek.csv
```

In this mode `ops` and `ops_s` count individual calls, including in the
mixed workload. Latencies cover one call. `MiB_s` is zero because the
calls return no file data. Use a separate CSV for each mode.

## Sequential scans

Use `--scan-kib N` to issue sequential reads of 8 to 4096 KiB in
multiples of 8 KiB. Each client starts at a different position when
there are enough full requests in the file. It wraps to the beginning
after the last full request, skipping any short tail. The benchmark
checks the markers on every 8 KiB page in the result. A file must be
at least as large as one read.

```sh
./bin/pfs_replica_bench '<pbd>' --size-mib 4096 \
  --scan-kib 128 --clients 1,4,16 --groups 8 --seconds 10 > scan-128.csv
```

To compare the two paths around the overlap limit, use `--scan-kib 1024`
and `--scan-kib 1032`. The first overlaps the data read with the poll.
The second polls first and skips the speculative buffer copy.

The CSV format is unchanged. For scans, each read counts one application
request regardless of how many 16 KiB fragments it covers. Compare
`MiB_s` across sizes and use a separate output file for each size.

## Interpret the CSV

Each `--groups` value sets `wakeup_concurrency` (1–256) in the benchmark
process. Each reader acts as a daemon worker with its own worker ID.
Its group is the worker ID modulo the requested count, independent of
the daemon's IPC queue count. Readers in one group share a pending
poll until the log thread closes it. Several groups can share a header
read. The sweep leaves the configuration file alone and creates no
metadata churn during measurement.

Each row covers one repeat, client count and group count. `reads_s` and
`MiB_s` count successful reads completed in the measured window after
warmup. Latencies cover the entire `pfs_pread` call. Percentiles use
microsecond histogram upper bounds with 256 bins per doubling above
512 µs. A short read, failed I/O or wrong page marker stops the sweep.
Progress goes to stderr and each completed CSV row is flushed to stdout.
