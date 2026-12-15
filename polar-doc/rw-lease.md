# RW Lease

PolarFS allows only one host at a time to mount a disk read-write (RW), and
enforces this with the RW lease.  When a host mounts a PBD read-write, it
acquires a lease stored in the shared `.pfs-paxos` file.
Any other host attempting an RW mount will either:

- Fail immediately with `EBUSY` if the current holder is alive and renewing.
- Wait for the lease to expire (default 33 seconds after the holder's last
  renewal) if the holder has crashed, then acquire the lease itself.

**No configuration is needed for basic operation**, but the hosts must meet
the [deployment requirements](#deployment-requirements) below.  The feature
is always active for RW mounts.  Read-only (RO) mounts are not affected —
multiple RO mounts can coexist with or without an RW holder.

This page is for operators. The protocol and its implementation are
described in the
[RW lease developer reference](internals/rw-lease-internals.md).

## How It Works

```mermaid
sequenceDiagram
    participant A as Host A
    participant D as Shared Disk (.pfs-paxos)
    participant B as Host B

    A->>D: mount RW → write lease record<br/>(host=A, FL_RW, timestamp=T)
    B->>D: mount RW attempt

    loop every 1s
        A->>D: renew → update timestamp<br/>(T, T+1, T+2, …)
    end

    B->>D: sees live lease
    D-->>B: EBUSY

    A->>D: umount → zero host sector<br/>(lease released)

    B->>D: mount RW
    D-->>B: succeeds
```

**Crash recovery:**

```mermaid
sequenceDiagram
    participant A as Host A
    participant D as Shared Disk
    participant B as Host B

    A->>D: mount RW → write lease (ts=T)

    loop renewing
        A->>D: renew …
    end

    destroy A
    A-xD: crash (no clean umount)

    B->>D: mount RW attempt
    D-->>B: A's record stale (ts=T, not updating) — wait…

    Note over D,B: after 33s: age(T) ≥ duration + skew + 1

    B->>D: lease expired → acquire
    D-->>B: success
```

The holder kills itself `paxos_lease_duration` seconds after its last lease
write if it has not renewed by then (see
[Process killed by the lease watchdog](#process-killed-by-the-lease-watchdog)).
Other hosts wait longer before taking over: they treat a record as live
until it is `paxos_lease_duration + paxos_clock_skew_max + 1` seconds old by
their own clock.  The extra margin covers the difference between the hosts'
clocks (`paxos_clock_skew_max`) and the whole-second resolution of the
timestamp (1s).

## Deployment Requirements

All hosts accessing the same disk must meet these requirements:

- Assign a unique host ID to each host, and do not use the disk's maximum
  host ID (`num_hosts`) for any of them.
- Give every PFS tool that mounts the disk read-write (`flushlog`, `fstrim`,
  `cp`, and so on) an explicit `-H` (`-s` and `-d` for `cp` between disks)
  that no other host or tool uses on any node at the same time.  A tool run
  without `-H` uses host ID `num_hosts` (see
  [`-H`](tools.md#syntax)), and lease scans skip
  the record of the scanning host's own ID.  Two nodes that use the same host ID therefore do not
  see each other's records and can both acquire the RW lease.
- Use the same `paxos_lease_duration` on every host, including PFS tools.
  Do not change it while any host holds or is acquiring an RW lease.
- Keep the difference between hosts' wall clocks within the
  `paxos_clock_skew_max` configured on every host.
- Synchronize clocks before starting PFS.  Configure time synchronization
  and VM clock management to avoid stepping `CLOCK_REALTIME` forward or
  backward while any host holds or is acquiring an RW lease.  This also
  applies to manual clock changes.  Keeping hosts synchronized with each
  other is not sufficient if their clocks step together.

Lease records use wall-clock timestamps, while the holder's watchdog uses
elapsed time (`CLOCK_BOOTTIME`).  A forward wall-clock step can make another
host consider a lease expired before its holder's watchdog fires, even when
both hosts have identical clocks and lease durations.  A backward wall-clock
step on the holder stops it from renewing the lease, because it schedules
renewals by wall-clock time, until its clock catches up with the time of the
last renewal.  A backward step of about `paxos_lease_duration` seconds or
more therefore gets the holder killed by its watchdog (see
[Process killed by the lease watchdog](#process-killed-by-the-lease-watchdog)).

Before a planned clock step or lease-duration change, prevent new RW lease
acquisitions and cleanly release all RW leases on the affected disk.  Resume
RW mounts only after clocks and configuration meet the requirements above.

These requirements are maintained by the operator; the lease protocol does
not enforce them across hosts.  Violating them can allow simultaneous RW
writers and corrupt the filesystem.

## Configuration

All settings are read from the PFS config file (default
`/etc/polarfs.conf`) when the filesystem is mounted.  Override the path
with the `PFS_CONFIG_PATH` environment variable.  They can also be
changed at runtime with `pfsadm config` (see
[Changing options at runtime](configuration.md#changing-options-at-runtime));
a new `paxos_lease_duration` applies from the holder's next lease write,
so the [deployment requirements](#deployment-requirements) apply to
runtime changes too.

| Setting | Default | Description |
|---------|---------|-------------|
| `paxos_lease_duration` | 30 | Seconds after its last lease write at which a holder that has not renewed kills itself.  Takeover after a crash waits `paxos_lease_duration + paxos_clock_skew_max + 1` seconds.  Must be the same on every host. |
| `paxos_clock_skew_max` | 2 | Maximum difference between hosts' wall clocks, in seconds.  Raising it lengthens the takeover wait after a crash by the same amount. |
| `log_paxos_lease` | 1 | Seconds between lease renewal writes. Must be significantly less than `paxos_lease_duration`. |
| `paxos_watchdog_enable` | 0 | **Disabled by default.** Set to `1` to enable `/dev/watchdog` hardware fencing.  This is a last-resort reboot mechanism for cases where a storage driver hang makes the process unkillable (stuck in kernel I/O).  Not needed in most deployments. |

Example config:

```ini
[common]
paxos_lease_duration=30
paxos_clock_skew_max=2
paxos_watchdog_enable=0
```

## Inspecting Lease State (`pfs lease`)

Use the `pfs lease` command to check who holds the RW lease on a PBD
(see also [lease](tools.md#lease) in the `pfs`
tools reference).  Look for `ACTIVE RW HOLDER` in the output.  If none
is shown, no host holds the lease, but an RW mount can still be delayed
or refused: by a `prepare phase` record of a host that is acquiring the
lease at the same time or that crashed while acquiring it, until the record
is `paxos_lease_duration + paxos_clock_skew_max + 1` seconds old, or by an
`ERROR reading sector` line (see
[EBUSY on RW mount](#ebusy-on-rw-mount)).

**Usage:**

```bash
sudo pfs -C <cluster> lease <pbdname>
```

**Example output:**

```
=== RW Lease Status for nvme1n1 ===
lease_duration: 30s
clock_skew_max: 2s
current_time:   1774095239 (2026-03-21 14:13:59)
num_hosts:      30
max_hosts:      254

host 1    flags=RW          gen=3     ballot=91
          timestamp=1774095238 (2026-03-21 14:13:58)  age=1s
          STATUS: ** ACTIVE RW HOLDER (expires in 32s) **

host 2    flags=RW          gen=1     ballot=32
          timestamp=1774094000 (2026-03-21 13:53:20)  age=1239s
          STATUS: expired 1206s ago
```

Here host 2 crashed while holding the lease, and host 1 took over after
its record expired.

**Field descriptions:**

| Field | Description |
|-------|-------------|
| `lease_duration` | `paxos_lease_duration` from the config file of the host running `pfs lease` |
| `clock_skew_max` | `paxos_clock_skew_max` from the same config file |
| `flags` | `RW` = holds/held RW lease; `PREPARE` = in ballot prepare phase; `RW\|PREPARE` = both; `none` = no flags |
| `gen` | Mount generation (increments on crash, resets on clean unmount) |
| `ballot` | Ballot of the acquired lease (`generation * num_hosts + host_id`); 0 for a record in the prepare phase, whose ballot is shown as `mbal` in `STATUS` |
| `timestamp` | Last renewal time (CLOCK_REALTIME epoch seconds) |
| `age` | Seconds since last renewal |
| `STATUS` | For an `RW` record: `ACTIVE RW HOLDER` with the seconds until the record is `lease_duration + clock_skew_max + 1` seconds old, or `expired` with the seconds since then.  For a `PREPARE` record: `prepare phase` with its ballot (`mbal`) |

The countdown uses the clock of the host running `pfs lease`; another
host's view can differ by up to the clock difference between the two.  Run
`pfs lease` with the same configuration as the hosts that mount the PBD, or
the countdown will not match theirs.

Empty host sectors (never used or cleanly released) are omitted from the
output.  A sector that cannot be read or holds a corrupt record is shown as
`host <n>  ERROR reading sector (rv=<code>)`; such a sector delays or
blocks RW mounts (see [EBUSY on RW mount](#ebusy-on-rw-mount)).  The output
ends with `No active RW lease holder.` if no record is an active holder, or
`All host sectors empty.` if no sector is in use.

## Common Scenarios

### Normal RW mount and unmount

```bash
# Mount RW on host 1
sudo pfs -H 1 -C disk touch /nvme1n1/myfile

# Unmount releases the lease automatically
# (lease sector is zeroed on clean shutdown)
```

### Second host blocked by live holder

```bash
# Host 1 has an active RW mount
# Host 2 tries RW:
sudo pfs -H 2 -C disk touch /nvme1n1/myfile
# pfs touch: mount nvme1n1 failed: device busy (RW lease held by another host) (err=-16)
```

### Recovery after crash

When a host crashes without unmounting:

1. Its lease record remains on disk with a stale timestamp.
2. Another host attempting RW mount will detect the stale record.
3. It polls once per second, waiting for the timestamp to advance.
4. Once the record is `paxos_lease_duration + paxos_clock_skew_max + 1`
   seconds old (33 seconds by default) without renewal, the lease is
   considered expired.
5. The new host acquires the lease and mounts RW.

### RO-to-RW promotion

A host can mount RO first and later promote to RW.  Internally this uses
`pfs_remount_rw`, which suspends the log thread, releases the old (RO)
paxos state, and acquires the RW lease.

If acquiring the RW lease fails (another host holds the lease, the lease
watchdog cannot be armed, an I/O error on the lease records), or
reclaiming orphaned files fails, the mount is restored to RO and the
error is returned.  The restored mount keeps following the changes of
the RW host and goes on serving its other RO clients.  The process exits
instead if the RO mount cannot be reloaded, if the device cannot be
reopened before the lease is acquired, or if starting the RW mount fails
after the lease is acquired.

### Copying a filesystem with `fscp` or chunk restore

`fscp` and chunk restore (the `pfs chunk` tool, or the libpfs
`pfs_chunkstream_write` API) copy the source's `.pfs-paxos` block, which
includes the source hosts' lease records.  They then clear all host
records on the destination, keeping only the journal header.  The copy
starts with no lease holders: its first RW mount does not wait, and each
host starts over at generation 1.  No host may have the destination
mounted while it is being written.

## Troubleshooting

The log lines quoted below are written to the PolarFS logs (see
[Logs](monitoring.md#logs)).

### EBUSY on RW mount

**Symptom:** Any RW operation fails with "device busy":

```
pfs touch: mount nvme1n1 failed: device busy (RW lease held by another host) (err=-16)
```

The message names the most common cause, but `EBUSY` has several:

| Cause | Log lines | Fix |
|-------|-----------|-----|
| Another host holds a live RW lease (its timestamp is being renewed). | `rw_lease_check: BUSY - host <n> holds live RW lease`, `rw_lease_wait: host <n> renewed lease … holder is alive` | Unmount the RW holder on the other host, or wait for it to finish.  Use `pfs lease` to identify which host holds the lease. |
| Several hosts tried to mount RW at the same time and all backed off.  At most one of them can win, but all of them can lose. | `rw_lease_verify_prepare: host <n> holds fresh RW lease … preempted`, `rw_lease_verify_prepare: host <n> has higher mbal …`, `rw_lease_check_conflict: host <n> has higher ballot … yielding` | Retry.  Each host clears its record when it backs off, so a later attempt can win; staggering the retries helps. |
| Another host crashed while acquiring the lease and left a record in the prepare phase with a higher ballot. | `rw_lease_verify_prepare: host <n> has higher mbal …`, `rw_lease_check_conflict: host <n> has higher ballot … yielding` | Retry after the record is `paxos_lease_duration + paxos_clock_skew_max + 1` seconds old.  `pfs lease` shows it as `prepare phase`, with its `age`. |
| Another host's lease sector cannot be read, or holds a corrupt record that keeps changing. | `rw_lease_bad: host <n> …`, `rw_lease_check: BUSY - host <n> sector unreadable or corrupt`, `pfs_rw_lease_verify_prepare: host <n> sector unreadable or corrupt (rv=…), preempted`, `pfs_rw_lease_check_conflict: host <n> sector unreadable or corrupt (rv=…), preempted` | Check the device for I/O errors.  A sector that cannot be read blocks RW mounts until it can be read again. |
| The mounting host stalled (suspend, CPU starvation, slow I/O) for so long that its own record could have expired for other hosts. | `rw_lease: host_id=<n> prepare expired before acquire completed, giving up`, `rw_lease: host_id=<n> RW record expired before conflict check completed, giving up` | Retry, and investigate the stall. |

A corrupt sector that does not change is not a cause of `EBUSY`: the mount
watches it for `paxos_lease_duration + paxos_clock_skew_max + 1` seconds
and, if its bytes stay the same, treats its writer as dead and proceeds
(`rw_lease_bad: host <n> corrupt sector unchanged for <s>s, treating its
writer as dead`).

### Stale lease after crash (long wait on mount)

**Symptom:** RW mount takes ~33 seconds before succeeding.

**Cause:** A previous holder crashed and its lease must expire before a new
host can acquire it.  A corrupt lease sector left by a crashed host causes
the same wait.

**Fix:** This is expected behavior.  The wait lasts until the record is
`paxos_lease_duration + paxos_clock_skew_max + 1` seconds old by the
mounting host's clock.  If the crashed host's clock was ahead, the wait is
longer by that difference: up to about 35 seconds with the defaults.  To
shorten it, lower `paxos_lease_duration` on every host (at the cost of less
tolerance for scheduling and I/O delays in the holder's renewals); see
[Deployment Requirements](#deployment-requirements) for how to change it
safely.  Lower `paxos_clock_skew_max` only if the hosts' clocks are known to
stay closer together.

### RW mount fails because the lease watchdog cannot be armed

**Symptom:** An RW mount or an RO-to-RW promotion fails, and the log shows

```
rw_lease: host_id=<n> cannot arm lease watchdog, giving up
```

preceded by `watchdog_open: sigaction failed`, `watchdog_open: timer_create
failed` or `watchdog: arming kill timer failed`.

**Cause:** The process could not set up the timer that kills it if lease
renewal stops.  Holding the lease without it is unsafe, so the host gives
the lease back and the mount fails.  A temporary shortage of kernel
resources (`EAGAIN` from `timer_create`) is reported as "out of memory"
(`ENOMEM`).

**Fix:** Check the process and system resource limits, then retry.

### Process killed by the lease watchdog

**Symptom:** The process is killed with `SIGKILL` (exit status 137), and
its stderr shows the message below.  `pfs` tools redirect stderr to
`/var/log/pfs-<pbdname>.log` when they mount the disk, so for a tool the
message is in that file, not on the terminal (see
[Tool log](monitoring.md#tool-log)).

```
fatal: RW lease watchdog expired — lease renewal stopped, killing process to prevent split-brain (SIGKILL)
```

**Cause:** The lease was not renewed for `paxos_lease_duration` seconds
after the last successful lease write was issued.  The kill timer fired
to prevent split-brain.  The timer counts time spent in system suspend, so
a host that resumes after its lease has expired is killed at once.

The log thread also fences the process: if its renewal writes keep failing
(`RW lease renewal failed rv=…`), it calls `abort()` once renewal has been
stale for `paxos_lease_duration` seconds (`fatal: RW lease expired …,
aborting to prevent split-brain`).  Whichever comes first ends the process.

If re-arming the timer after a renewal fails (`watchdog: arming kill timer
failed`), the earlier deadline stands, so the process can be killed even
though its renewals succeed.

**Fix:** Investigate why renewal stopped: the log thread was blocked (I/O
hang, deadlock, CPU starvation), lease writes failed, or the host was
suspended.  Check system logs for disk errors or resource exhaustion.
