# Cross-Host RW Lease — Developer Reference

## Overview

PolarDB-FS enforces single-writer mutual exclusion across hosts using a
disk-based RW lease protocol inspired by
[sanlock delta leases](https://pagure.io/sanlock).  When a host mounts a
PBD read-write, it acquires a lease by writing a host record into the
shared `.pfs-paxos` file.  Other hosts see this record and either wait for
it to expire (crash recovery) or fail immediately with `EBUSY` (live
holder).  A background log thread renews the lease every second, and a
mandatory kill timer ends the process before other hosts may treat the
lease as expired if renewal stops.

Hosts never compare their clocks directly.  Each host writes its own
`CLOCK_REALTIME` into its record, and readers age records by their own
`CLOCK_REALTIME`, allowing for a bounded clock difference between hosts
(see [Clock Model](#clock-model)).

## On-Disk Format

### `.pfs-paxos` file layout

```
Sector 0              pfs_leader_record_t   (filesystem metadata, log pointers)
Sector 1              pfs_host_record_t     host 1
Sector 2              pfs_host_record_t     host 2
  ...
Sector max_hosts      pfs_host_record_t     host max_hosts
```

Each sector is 4096 bytes (`PBD_SECTOR_SIZE`); `mkfs` accepts `-s` but
ignores it, so every filesystem uses this size.  A 512-byte host record
fills the start of its sector.
Host records occupy sectors 1 through `max_hosts` (default 254).

### `pfs_host_record_t` (512 bytes, defined in `pfs_paxos.h`)

| Offset | Size | Field            | Description |
|--------|------|------------------|-------------|
| 0      | 4    | `hr_magic`       | `0xcafebabe` (`PFS_HOST_MAGIC`) or 0 if empty |
| 4      | 4    | `hr_flags`       | Bitmask: `PFS_HOST_FL_RW` (0x01), `PFS_HOST_FL_PREPARE` (0x02) |
| 8      | 4    | `hr_host_id`     | 1..max_hosts |
| 12     | 4    | `hr_generation`  | Mount epoch: `prev+1` after crash, `1` after clean start |
| 16     | 8    | `hr_timestamp`   | Writer's `CLOCK_REALTIME` seconds at the last write |
| 24     | 8    | `hr_mbal`        | Highest ballot promised (Phase 1 prepare) |
| 32     | 8    | `hr_bal`         | Ballot of accepted/acquired lease (Phase 2) |
| 40     | 468  | `hr_unused`      | Reserved (zeroed) |
| 508    | 4    | `hr_checksum`    | CRC32C of bytes 0..507 |

A `static_assert` ensures the struct is exactly 512 bytes.

`pfs_host_record_read` classifies a sector as:

- **empty** (returns 0) — only if all 512 bytes are zero, which is what a
  release writes.  A zero magic with any other byte set is corrupt.
- **valid** (`PFS_OK`) — correct magic and checksum.
- **corrupt** (`PFS_HOST_EMAGIC`, `PFS_HOST_ECHECKSUM`) — the record bytes
  are still returned, so callers can tell whether the sector changes.
- **unreadable** — any other negative return (I/O error, timeout).

### Migration / backward compatibility

An all-zero sector means "no holder" — the same state as a freshly
formatted filesystem.  Existing PBDs formatted before the lease feature
was added have zero host sectors and work without any migration step.

## Clock Model

A record's liveness is judged by `host_record_live()`:

```
age  = reader's CLOCK_REALTIME seconds − hr_timestamp     (signed)
live = age < paxos_lease_duration + paxos_clock_skew_max + 1
```

`lease_expiry_age()` returns the right-hand side (33s with the defaults).
A timestamp in the reader's future (writer's clock ahead) has a negative
age and is live.

The holder's side of the bargain is the kill timer: it fires
`paxos_lease_duration` after the holder's last successful lease write was
issued, measured on `CLOCK_BOOTTIME`.  Each lease write reads
`CLOCK_BOOTTIME` first and `CLOCK_REALTIME` second, so the kill deadline is
no later than `paxos_lease_duration` after the instant recorded in
`hr_timestamp`, which is that instant truncated to whole seconds.  The
holder is therefore dead before its record's age reaches
`paxos_lease_duration + 1` by its own clock, and before it reaches
`paxos_lease_duration + paxos_clock_skew_max + 1` by any clock at most
`paxos_clock_skew_max` ahead of its own.

This holds only if:

- every host, including PFS tools, uses the same `paxos_lease_duration`;
- hosts' `CLOCK_REALTIME` differ by at most `paxos_clock_skew_max`;
- `CLOCK_REALTIME` is not stepped while a lease is held or being acquired.
  The holder fences itself on `CLOCK_BOOTTIME` while others age its record
  on `CLOCK_REALTIME`, so a forward step on the readers (or on all hosts at
  once) makes them expire the record early.

None of these is enforced by the protocol; they are the operator's
responsibility (see
[Deployment Requirements](../rw-lease.md#deployment-requirements)).

`CLOCK_BOOTTIME` (`LEASE_CLOCK` in `pfs_paxos.cc`) is used for all of a
host's own deadlines: when its lease writes were issued, the kill timer,
the acquisition expiry guards, and how long it has watched another host's
bad sector.  Unlike `CLOCK_MONOTONIC` it keeps counting during system
suspend, as other hosts' `CLOCK_REALTIME` does, so a resumed host cannot
think a record that others have already expired is still live.  Its
readings are only compared with each other on the same host.

## Protocol

RW lease acquisition uses a two-phase Disk Paxos protocol (Gafni &
Lamport, 2003) adapted for single-value RW exclusion.  Each host has a
dedicated 512-byte sector on the shared paxos file.  A host that wants
the RW lease writes its own sector; it never writes another host's
sector during normal operation.

Every host computes a **ballot** = `generation × num_hosts + host_id`.
Because `host_id` is unique and in 1..`num_hosts`, no two hosts ever
produce the same ballot.  Ballots only arbitrate
between hosts that are acquiring concurrently: a live RW record of
another host refuses the acquisition whatever its ballot, so the highest
ballot does not always win.

The acquire path runs these steps:

1. **Bad sectors** — scan all other host sectors and watch any that are
   unreadable or corrupt until they can be judged (see
   [Bad-Sector Handling](#bad-sector-handling)).  Corrupt sectors whose
   writer is found dead are remembered, with their bytes, for the rest of
   the acquisition.

2. **Pre-check** — scan all host sectors for a live RW holder
   (`FL_RW` and `host_record_live()`).  If one is found, poll its sector
   until the timestamp advances (holder alive: `EBUSY`), the sector is
   cleared, or the record expires.  An unreadable or corrupt sector that
   is not a remembered dead one fails the acquisition with `EBUSY`.

3. **Prepare (Phase 1)** — write our sector with `FL_PREPARE` and
   `hr_mbal = ballot`.  This announces our intent to acquire.

4. **Verify prepare** — re-read all other sectors.  We are preempted
   (clear our sector, return `EBUSY`) if any live record is `FL_RW`
   (any ballot) or has `mbal` ≥ ours, or if any sector is unreadable or
   corrupt other than a remembered dead one.

5. **Acquire (Phase 2)** — write our sector with `FL_RW` and both
   `hr_mbal = hr_bal = ballot`.  Then give up (clear, `EBUSY`) if
   `paxos_lease_duration` has passed since the prepare write was issued.

6. **Conflict check** — re-read all sectors one final time.  This
   catches the race where two hosts both passed verify before either
   wrote Phase 2.  If a live `FL_RW` or `FL_PREPARE` record has a higher
   ballot, or a sector is unreadable or corrupt as in step 4, we clear
   our sector and return `EBUSY`.  Then give up if `paxos_lease_duration`
   has passed since the acquire write was issued.

7. **Arm the kill timer** — if the timer cannot be set up, clear our
   sector and fail.  Only then is the lease held.

**Why verify refuses any live RW record.**  The pre-check runs before our
prepare is on disk, so another host can complete its whole acquisition
after it.  That host's conflict check may also have run before our prepare
landed, in which case it will never yield to us, and its renewals read no
other sectors.  But any host that acquired without seeing our prepare wrote
`FL_RW` before we re-read in step 4, so refusing every live `FL_RW` there
keeps the lease exclusive.  Comparing ballots alone would let a late,
higher-ballot host mount RW next to an established holder.

**Liveness trade-off.**  Concurrent acquirers can now all lose.  If a
lower-ballot host writes `FL_RW` before a higher-ballot host's prepare
lands, the lower one yields to that prepare in its conflict check, and the
higher one yields to the `FL_RW` in verify.  Both clear their sectors, so a
retry can win.

**Why the expiry guards.**  Each step must complete while our previous
record is still live to every other host.  A host that passed verify and
then stalled (or was suspended) until its `PREPARE` expired could have been
ignored by a second host, which then acquired, possibly with a lower
ballot.  On resuming, the first host's conflict check would see only that
lower ballot and let it take the lease too.  The guard after acquire
catches this.  The guard after the conflict check does the same for the
`FL_RW` record; from then on the kill timer, armed from the same write,
fences the host if it stalls.

After a successful acquire the log thread periodically renews the lease
by rewriting the sector with a fresh timestamp (same ballot).  Other
hosts see the advancing timestamp and treat the lease as live.  When the
holder unmounts cleanly it zero-writes the sector, signalling immediate
release.

### Full acquisition flow

```
pfs_leader_load(mnt)
  │
  ├─ read + verify leader record (sector 0)
  │
  ├─ pfs_rw_lease_wait_bad_sectors()   ← watch unreadable/corrupt sectors
  │    ├─ corrupt bytes change         → return -EBUSY
  │    ├─ unreadable for the window    → return -EBUSY
  │    └─ corrupt, unchanged for window → remember as dead
  │
  ├─ pfs_rw_lease_check()              ← scan all host sectors
  │    │
  │    ├─ bad sector, not dead?        → return -EBUSY
  │    └─ live RW holder found?
  │         ├─ yes → pfs_rw_lease_wait_and_check(blocker_id)
  │         │         ├─ timestamp advances  → return -EBUSY (alive)
  │         │         ├─ record expired      → re-check all hosts
  │         │         ├─ sector cleared      → re-check all hosts
  │         │         └─ sector goes bad     → re-check (fails closed)
  │         └─ no  → continue
  │
  ├─ read old host record → set mnt_host_generation
  │
  ├─ pfs_rw_lease_prepare()            ← Phase 1: write FL_PREPARE + mbal
  │                                       (records prepare issue time)
  │
  ├─ pfs_rw_lease_verify_prepare()     ← re-read all sectors
  │    └─ live FL_RW, mbal ≥ ours,
  │       or bad sector?               → clear sector, return -EBUSY
  │
  ├─ pfs_rw_lease_acquire()            ← Phase 2: write FL_RW + bal + timestamp
  │
  ├─ prepare issued ≥ duration ago?    → clear sector, return -EBUSY
  │
  ├─ pfs_rw_lease_check_conflict()     ← re-read all sectors
  │    └─ higher ballot or bad sector? → clear sector, return -EBUSY
  │
  ├─ acquire issued ≥ duration ago?    → clear sector, return -EBUSY
  │
  ├─ paxos_watchdog_open()             ← arm kill timer (+ /dev/watchdog)
  │    └─ failed?                      → clear sector, return error
  │
  └─ mnt_rw_lease_held = true
```

### Phase details

| Phase | Function | Writes | Reads | Checks | Returns |
|-------|----------|--------|-------|--------|---------|
| Bad sectors | `pfs_rw_lease_wait_bad_sectors` | — | All other sectors, then bad ones (1/s polls) | Unreadable / corrupt; corrupt bytes changing | 0 (+dead set) or -EBUSY |
| Pre-check | `pfs_rw_lease_check` | — | All other sectors | `FL_RW` + live; bad sector not in dead set | 0 or -EBUSY (+blocker_id, 0 for a bad sector) |
| Wait | `pfs_rw_lease_wait_and_check` | — | Blocker sector (1/s polls) | ts-advance / expiry / clear / bad | 0 or -EBUSY |
| Prepare | `pfs_rw_lease_prepare` | Own sector: `FL_PREPARE`, `mbal=ballot` | — | — | 0 or I/O error |
| Verify | `pfs_rw_lease_verify_prepare` | — | All other sectors | Live `FL_RW`, live record with `mbal ≥ ours`, bad sector | 0 or -EBUSY |
| Acquire | `pfs_rw_lease_acquire` | Own sector: `FL_RW`, `bal=ballot`, timestamp | — | Prepare issued < duration ago (in caller) | 0, I/O error, or -EBUSY |
| Conflict | `pfs_rw_lease_check_conflict` | — | All other sectors | Live `FL_RW`/`FL_PREPARE` with higher ballot, bad sector; then acquire issued < duration ago (in caller) | 0 or -EBUSY |
| Watchdog | `paxos_watchdog_open` | — | — | Kill timer created and armed | 0 or error (`-EAGAIN` reported as `-ENOMEM`) |

Every write records its issue time on `LEASE_CLOCK` in
`mnt_lease_write_time`, only if the write succeeds.  The `-EAGAIN` mapping
exists because `pfs_mount()` retries `-EAGAIN` without limit.

### Release

`pfs_leader_unload` → `paxos_watchdog_close` → `pfs_rw_lease_release`
(zero-writes the host sector).  Called from `pfs_umount`, the failed-mount
path, `pfs_remount_ro`, and `pfs_remount_rw` (before re-acquiring).
`pfs_umount` and the failed-mount path stop and join the log thread before
calling `pfs_leader_unload`, so no renewal can follow the clear.
`pfs_leader_unload` copes with a partly loaded leader.

### Failed promotion

`pfs_remount_rw` restores the RO mount and returns the error for every
failure of `pfs_leader_load`, not only `-EBUSY`.  None of them leaves the
lease held or the kill timer armed; a record of ours left behind by an
I/O error is never renewed and expires.  If the RO reload itself fails
(the device has failed), the process exits.  Errors are returned as is,
paxos codes such as `PFS_AIO_TIMEOUT` included, and `pfs_mount_strerror`
describes them.

pfsd keeps the restored RO mount for its other RO clients, so
`pfs_remount_rw` restarts the poll thread it stopped at the start.
Without it an idle mount would stop following the journal and, once the
RW host trimmed past it, the next read would exit the process ("meta
data need reloading" in `pfs_log_poll`).

A `pfs_orphans_reclaim` failure comes after the lease is acquired and
the mount is RW.  `pfs_remount_rw` demotes it with `pfs_remount_ro`,
which gives the lease back, and returns the error; `pfs_mount` unmounts
on the same failure.  Both restore paths recreate the admin socket.

Other failures are not recovered: reopening the device, `pfsdev_info` or
the RW-type check before the load, and `pfs_poll_start`, `pfs_bd_start`,
a `pfs_mount_sync` error other than `-EAGAIN`, or `pfs_admin_init` after
it, all exit the process.

## Bad-Sector Handling

A host sector that cannot be read, or holds a corrupt record, carries no
usable owner or timestamp.  Treating it as empty would let a single bad
read of a live holder's sector admit a second writer, so the acquisition
fails closed instead.

`pfs_rw_lease_wait_bad_sectors` runs first and watches each such sector on
`LEASE_CLOCK`, re-reading it every second:

- **becomes empty or valid** — dropped from the watch; the normal checks
  judge it.
- **corrupt bytes change** — someone is writing it: `-EBUSY`.
- **corrupt bytes unchanged for the window** — its writer is dead: a live
  host rewrites its sector every second, and its kill timer fires
  `paxos_lease_duration` after its last write.  The sector and its bytes
  are added to the dead set.
- **unreadable for the window** — can't tell: `-EBUSY`.

The window is `lease_expiry_age()`, the age at which a valid record
expires.  It starts when the read that saw the sector's current state
*returned*: the bytes were written before then, so a live writer must write
again within `paxos_lease_duration` of that point, and starting earlier
(for example before a slow scan) would end the window too soon.  A sector
that switches between corrupt and unreadable restarts its window; more than
two switches (enough for one transient read error on a dead sector) fail
the acquisition with `-EBUSY`.

The later checks (pre-check, wait, verify, conflict) ignore a bad sector
only while it still holds exactly the bytes recorded in the dead set
(`lease_sector_dead()`), and fail closed on any other bad sector.

## Ballot Generation

```
ballot = generation * num_hosts + host_id
```

This produces a globally unique ballot:

- **`generation`** is set on each RW mount: `prev + 1` if the host's
  previous record is still on disk (after a crash), `1` if its sector is
  empty (after a clean unmount).  RO mounts do not set it.
- **`num_hosts`** is fixed at format time (leader record field).
- **`host_id`** is unique per host (1..num_hosts).

The interleaved numbering ensures that for any two hosts with the same
generation, the one with the higher host_id has the higher ballot, and
that a host with a higher generation has a higher ballot than any host
with a lower one (since `host_id ≤ num_hosts`).  A host's ballot is not
monotonic across mounts: it drops back after a clean unmount, when the
generation restarts at 1.

## Renewal

The log thread (`pfs_log_thread_entry` in `pfs_log.cc`) handles lease
renewal:

```
Every log_paxos_lease seconds (default 1s):
  if log_state != LOGST_SUSPENDED
     AND mnt_rw_lease_held == true:
       if pfs_rw_lease_renew(mnt) succeeds:   ← writes fresh timestamp
           paxos_watchdog_pet(mnt)            ← re-arms kill timer from this write
       else if renewal stale ≥ paxos_lease_duration:
           abort()                            ← self-fence backstop
```

`pfs_rw_lease_renew` rewrites the whole record without reading it, so a
corrupted own sector is repaired by the next renewal (Group J).

**LOGST_SUSPENDED gate**: After `pfs_log_suspend` returns, the log
thread loops back to the top of the do-loop before blocking.  Without the
gate, it would execute a renewal write that races with
`pfs_leader_unload`'s zero-write during `pfs_remount_ro` or `pfs_umount`.
The gate blocks renewal only in `LOGST_SUSPENDED` — not `LOGST_NOTLOADED`
(journal replay phase), where the lease was just acquired and must stay
alive.  Renewal never runs in `LOGST_STOP`: the loop exits in the
iteration that handles STOP.

## Wait-and-Check

`pfs_rw_lease_wait_and_check` polls the blocker's sector every 1 second.
Outcomes:

1. **Timestamp advances** → holder is alive and renewing.  Return `-EBUSY`
   immediately (fast path, avoids waiting the full lease window).

2. **Timestamp unchanged until the record is no longer live** (age ≥
   `lease_expiry_age()`) → blocker has died.  Call `pfs_rw_lease_check` to
   re-verify no other host acquired in the meantime.

3. **Sector cleared** → holder unmounted cleanly.  Call
   `pfs_rw_lease_check` to re-verify.

4. **Sector unreadable or corrupt** → call `pfs_rw_lease_check`, which
   fails closed unless the sector matches a dead-set entry.

The expiry is an age, not a bound on the wait: a timestamp from a writer
whose clock is ahead starts with a negative age, so with the defaults and
a timestamp 2s ahead the wait approaches 35s, plus up to 1s of polling and
the time the reads take.

### Freshest-blocker optimization (multiple stale records)

Only one host can hold the RW lease at a time, but multiple stale RW
records can accumulate if successive holders crash without cleaning up
(e.g. host A crashes, host B acquires and also crashes, leaving two
uncleared RW records with timestamps T and T+1).

`pfs_rw_lease_check` selects the blocker with the **freshest** timestamp
among all live RW records.  Waiting for the freshest record to expire
guarantees all older records have also expired.  This keeps wait-and-check
to a single `lease_expiry_age()` window even with N stale records.

## Watchdog

Three layers ensure the process stops writing before other hosts may treat
its lease as expired.  Layers 1 and 2 are always active; `/dev/watchdog`
(layer 3) is **disabled by default** (`paxos_watchdog_enable=0`) and must
be explicitly opted into:

```
Layer 1: Log thread self-fence (backstop)
  │  Log thread calls abort() once renewal has failed for
  │  paxos_lease_duration seconds (measured on CLOCK_REALTIME
  │  from the last successful renewal).
  │  Covers: lease writes failing while the log thread runs.
  │
  ▼
Layer 2: POSIX timer SIGKILL (mandatory)
  │  timer_create(CLOCK_BOOTTIME) delivers SIGUSR2 at an absolute
  │  deadline: mnt_lease_write_time + paxos_lease_duration.
  │  SIGUSR2 handler prints diagnostic, raises SIGKILL.
  │  Covers: log thread hang, deadlock, runaway, failing writes,
  │  suspend past the deadline.
  │
  ▼
Layer 3: /dev/watchdog reboot (optional, paxos_watchdog_enable=1)
  │  Kernel hardware/software watchdog.
  │  Covers: entire kernel stuck in D state.
  │  Last resort — machine reboot.
```

The kill timer is the actual fence; layer 1 cannot fence a stalled log
thread, since it runs on that thread.

Kill-timer details:

- **Mandatory.**  `paxos_watchdog_open` returns an error if `sigaction`,
  `timer_create` or the first `timer_settime` fails (deleting the timer if
  arming fails), and `pfs_leader_load` then clears our sector and fails
  the acquisition.
- **Absolute deadline** (`TIMER_ABSTIME`) from when the last successful
  lease write was *issued*, not when it completed: slow writes cannot
  extend it, and a suspend between reading the clock and arming the timer
  cannot move it.  A deadline already past fires at once.
- **`CLOCK_BOOTTIME`**, so time spent suspended counts and a host that
  resumes after its lease expired is killed immediately.
- **Re-armed on each renewal** by `paxos_watchdog_pet`.  If re-arming
  fails, the error is only logged: the earlier deadline stands and still
  fences the process.

`/dev/watchdog` is opened only when `paxos_watchdog_enable=1`; failing to
open it is logged and does not fail the acquisition.

On clean shutdown, `paxos_watchdog_close` disarms both: zero-interval for
the timer, magic `'V'` byte for `/dev/watchdog`.

## Copies: `fscp` and Chunk Restore

`fscp` and chunk restore copy the source's paxos file block, host records
included, then call `paxos_leader_reset()`.  Chunk restore here means the
`pfs chunk` tool and the libpfs chunk stream API, whose
`chunk_write_finish` (called from `pfs_chunkstream_write`) resets after
writing chunk 0.  The copied records describe
the source's hosts: a recent RW or PREPARE record, or one torn by copying
it while its host rewrote it, would make the first RW mount of the copy
wait out a lease nobody holds there, and every host would carry the
source's generation over.

`paxos_leader_reset()` reads and checks the leader record (checksum,
magic, sector size, `max_hosts`), which also confirms the paxos file is
where it is about to write, and zeroes host sectors 1..`max_hosts`.  It writes nothing if the
leader record is unusable.  The leader record is kept, since its log
pointers describe the copied journal.  No host may have the destination
mounted.

## Code Paths

| Function | File | Description |
|----------|------|-------------|
| `host_record_live` | `pfs_paxos.cc:136` | Liveness rule: age < `lease_expiry_age()` |
| `pfs_leader_load` | `pfs_paxos.cc:514` | Full lease acquisition (bad sectors → check → prepare → verify → acquire → conflict → watchdog) |
| `pfs_leader_unload` | `pfs_paxos.cc:663` | Release lease (watchdog close → zero-write → unlock) |
| `pfs_host_record_read` | `pfs_paxos.cc:817` | Read and classify a host sector (empty / valid / corrupt / unreadable) |
| `pfs_rw_lease_wait_bad_sectors` | `pfs_paxos.cc:962` | Watch unreadable/corrupt sectors; build the dead set |
| `pfs_rw_lease_check` | `pfs_paxos.cc:1085` | Scan all host sectors for live RW holder |
| `pfs_rw_lease_prepare` | `pfs_paxos.cc:1180` | Phase 1: write FL_PREPARE with ballot |
| `pfs_rw_lease_verify_prepare` | `pfs_paxos.cc:1253` | Phase 1 verify: refuse live FL_RW, higher ballots, bad sectors |
| `pfs_rw_lease_check_conflict` | `pfs_paxos.cc:1348` | Post-acquire: detect concurrent higher-ballot acquires |
| `pfs_rw_lease_wait_and_check` | `pfs_paxos.cc:1428` | Poll blocker until expired/released/alive |
| `pfs_rw_lease_acquire` | `pfs_paxos.cc:1512` | Phase 2: write FL_RW with ballot + timestamp |
| `pfs_rw_lease_renew` | `pfs_paxos.cc:1626` | Write fresh timestamp (called by log thread) |
| `pfs_rw_lease_release` | `pfs_paxos.cc:1670` | Zero-write host sector |
| `paxos_kill_timer_arm` | `pfs_paxos.cc:1721` | Arm kill timer at `mnt_lease_write_time + duration` |
| `paxos_watchdog_open` | `pfs_paxos.cc:1763` | Create and arm kill timer (mandatory) + open /dev/watchdog |
| `paxos_watchdog_pet` | `pfs_paxos.cc:1815` | Re-arm kill timer + pet /dev/watchdog |
| `paxos_watchdog_close` | `pfs_paxos.cc:1830` | Disarm both watchdogs |
| `paxos_leader_reset` | `pfs_chunk.cc:198` | Clear copied host records after `fscp` / chunk restore |
| `pfs_remount_rw` | `pfs_mount.cc:1958` | RO→RW promotion; lease or orphan-reclaim failure restores RO |
| `pfs_remount_ro` | `pfs_mount.cc:2160` | RW→RO demotion; suspends log, unloads leader |
| `pfs_mount_strerror` | `pfs_mount.cc:2337` | Describe errno and paxos error codes from mount/remount |
| Log thread renewal | `pfs_log.cc:~1701` | Periodic renewal gated by `log_state != LOGST_SUSPENDED`; self-fence |

## Configuration

All options are read from the config file at mount time.  The config
file path defaults to `/etc/polarfs.conf` but can be overridden via the
`PFS_CONFIG_PATH` environment variable.  None of the `paxos_*` options is
restart-only, so `pfsadm config -s` and `-r` change them live: a new
`paxos_lease_duration` is used from the next `paxos_kill_timer_arm` and
by every liveness check after the change.

| Variable | Default | Description |
|----------|---------|-------------|
| `paxos_lease_duration` | 30 | Seconds from a lease write's issue to the holder's kill deadline |
| `paxos_clock_skew_max` | 2 | Maximum `CLOCK_REALTIME` difference between hosts, seconds (must be ≥ 0) |
| `log_paxos_lease` | 1 | Seconds between lease renewal writes by the log thread |
| `paxos_watchdog_enable` | 0 | Set to 1 to enable `/dev/watchdog` (Layer 3 fencing), 0 to disable it |
| `PFS_CONFIG_PATH` | (env var) | Override config file path (default: `/etc/polarfs.conf`) |

Config file format (INI-style):

```ini
[common]
paxos_lease_duration=30
paxos_clock_skew_max=2
paxos_watchdog_enable=0
```

## Assumptions

1. **512-byte atomic writes** — The underlying block device must guarantee
   atomic writes of at least 512 bytes (the size of `pfs_host_record_t`).
   This is true for all modern storage devices and loop devices on Linux.

2. **Bounded clock difference, no clock steps** — See
   [Clock Model](#clock-model): the same `paxos_lease_duration` on every
   host, `CLOCK_REALTIME` differences within `paxos_clock_skew_max`, and
   no `CLOCK_REALTIME` steps while a lease is held or being acquired.

3. **Unique host IDs** — Each host mounting the same PBD must use a unique
   `host_id` (1..num_hosts).  Local file locking
   (`paxos_hostid_local_lock`) prevents two processes on the same node from
   claiming the same ID.

4. **Sufficient paxos file sectors** — The `.pfs-paxos` file must have at
   least `max_hosts + 1` sectors.  This is guaranteed by `pfs_leader_init`
   during `mkfs`.

## Test Helper: `pfs_lease_hold`

Source: `src/pfsd_unittest/pfs_lease_hold.cc`

`pfs_lease_hold` is a standalone binary used by the test suite to hold
mounts open, simulate crashes and stalls, inject corruption and failures,
and trigger promote/demote operations.  It is **not** a production tool —
it exists solely for testing.  It links `libpfs_test`, the libpfs sources
compiled with `PFS_TEST`, which adds the test hooks (delays before prepare
and acquire, sector read faults, clock offsets and suspend emulation, kill
timer failures).  Every mode acts as a host of its own: it skips the
node-local lock that admits one RW mount per node, so RW mounts racing on
one machine reach the lease protocol.

**Usage:**

```
pfs_lease_hold <cluster> <pbdname> <hostid> <mode> [mode args]
```

**Modes:**

| Mode | Description |
|------|-------------|
| `rw` | Mount RW, print `MOUNTED`, block until `SIGTERM`, unmount cleanly.  If the mount fails, print `MOUNT_FAILED:<errno>` and exit 2; so do all modes described as "like `rw`". |
| `ro` | Mount RO, print `MOUNTED`, block until `SIGTERM`, unmount cleanly. |
| `rw-delay-prepare <ms>` | Like `rw`, but sleep between the live-holder check and prepare, printing `PREPARE_DELAY` / `PREPARE_RESUMED`. (Group M) |
| `rw-delay-acquire <ms>` | Like `rw`, but sleep between verify and acquire, printing `ACQUIRE_DELAY` / `ACQUIRE_RESUMED`. (Group M) |
| `rw-suspend-acquire <ms>` | Like `rw-delay-acquire`, but the pause emulates a system suspend: afterwards this host's `CLOCK_MONOTONIC` readings exclude it, as a suspend would.  Lease deadlines use `CLOCK_BOOTTIME`, which the hook leaves alone, so the test (TC-M9) checks that the lease clock still counts the pause. (Group M) |
| `rw-clock-offset <sec>` | Like `rw`, but shift every timestamp this host writes by `<sec>` seconds (may be negative), as if its clock were skewed. (Group M) |
| `rw-bad-read <target> <corrupt\|eio> <ms>` | Like `rw`, but for `<ms>` after the first read of `<target>`'s sector, its reads come back corrupt or fail with `EIO`. (Group I) |
| `rw-slow-corrupt <target> <delay_ms> <eio_ms> [nochange]` | Like `rw`, but `<target>`'s sector emulates a writer that writes as late as its kill deadline allows: `EIO` for `<eio_ms>`, then a read taking `<delay_ms>` extra that returns corrupt bytes A, then different corrupt bytes B from `paxos_lease_duration − 0.5s` later (always A with `nochange`: a dead writer). (Group I) |
| `rw-kill-timer-fail <create\|arm\|rearm>` | Like `rw`, but creating the kill timer, every arming of it, or every arming after the first (renewals) fails. (Group N) |
| `promote` | Mount RO, print `MOUNTED_RO`, wait for `SIGUSR1`, then call `pfs_remount` to promote to RW. Prints `MOUNTED_RW` on success.  On failure prints `REMOUNT_FAILED:<errno>`, checks the restored RO mount (`MOUNT_USABLE` or `MOUNT_UNUSABLE:<errno>`) and the refcounts (`REFCOUNT_OK` or `REFCOUNT_BAD:...`), then reads through the mount again on each further `SIGUSR1` (`RECHECK_USABLE` or `RECHECK_UNUSABLE:<errno>`). |
| `promote-kill-timer-fail <create\|arm>` | Like `promote`, but creating or arming the kill timer fails when promoting. (Group N) |
| `promote-orphans-fail` | Like `promote`, but reclaiming orphans fails with `EIO` after the promotion has acquired the lease. (Group G) |
| `demote <ro_hostid>` | Mount RW with `hostid`, register RO client with `ro_hostid`. On `SIGUSR1`, release RW client via `pfs_mount_release` (triggers `pfs_remount_ro`). Prints `DEMOTED_RO` on success. |
| `self-corrupt-renew` | Mount RW, on `SIGUSR1` corrupt own paxos sector (bad checksum), sleep 3s for the log thread renewal to repair it, report `SELF_HEALED` or `SELF_HEAL_FAILED:<rv>`. (Group J) |
| `corrupt-sector <target> <badmagic\|badchecksum>` | Mount RW as `hostid`, write a corrupt record to `<target>`'s sector, unmount. Prints `CORRUPT_WRITTEN`. (Group I) |
| `write-two-records <target1> <target2>` | Mount RW, write fresh RW records for two foreign host IDs (simulates multiple stale crash records), unmount cleanly. Prints `WRITTEN`. (Group L) |
| `write-prepare-record <target> <generation>` | Mount RW, write `FL_PREPARE` record for a foreign host with a specified generation (controls ballot), unmount cleanly. Prints `PREPARE_WRITTEN`. (Group M) |
| `watchdog-stall` | Mount RW, on `SIGUSR1` suspend the log thread without unloading the leader, so renewal stops with the kill timer still armed. Prints `STALLED`; the timer then kills the process. (Group N) |
| `refcount-multi <hostB>`, `refcount-ro-only <hostB>`, `refcount-reject`, `refcount-three-client <hostB> <hostC>` | Self-checking pfsd mount refcount and host_id transfer scenarios; print `PHASE_N_OK`/`FAIL` per phase, then `ALL_PHASES_OK` or `SOME_PHASES_FAILED`. (Group O) |

**Exit codes:** 0 = clean, 1 = bad usage, 2 = mount/I/O failure.

The shell test helpers in `test/lease/common.sh` (`start_rw_holder`,
`stop_holder`, `start_promote_holder`, `trigger_promote`,
`race_rw_mounts`, `expect_mount_refused`, etc.) wrap `pfs_lease_hold` and
handle output parsing, timeouts, and PID management.
`refusal_problem` checks that a refused mount exited normally with status
2, the expected errno and the expected log lines, so a crash does not
count as losing a race.  `failed_promote_problem` checks that a failed
promotion left the process alive with the expected errno, a usable RO
mount and correct refcounts.

## Test Suite

Tests live in `test/lease/` and are run via:

```bash
sudo ./test/lease/run-lease-tests.sh
```

The suite writes `paxos_lease_duration` and `paxos_clock_skew_max` into a
temporary config file (`PFS_CONFIG_PATH`), and its wait budgets allow for
the full expiry age `LEASE_TEST_DURATION + LEASE_TEST_CLOCK_SKEW + 1`.

### Environment variables

| Variable | Default | Description |
|----------|---------|-------------|
| `LEASE_TEST_DURATION` | 5 | `paxos_lease_duration` for tests |
| `LEASE_TEST_CLOCK_SKEW` | 1 | `paxos_clock_skew_max` for tests |
| `LEASE_TEST_SECTOR_SIZE` | 4096 | Sector size the tests use to locate host sectors.  Passed to `mkfs -s`, which ignores it, so it must stay 4096 |
| `LEASE_TEST_CLUSTER` | `disk` | Cluster passed to `pfs` and `pfs_lease_hold` |
| `LEASE_TEST_TRACE_PLEVEL` | 3 | `trace_plevel` for tests (3=info, 4=debug) |
| `TEST_LOOP_DEVICE` | `/dev/loop100` | Loop device to use |
| `TEST_LOOP_DEVICE_NAME` | `loop100` | PBD name of that device, also used for the PFS log path; set it together with `TEST_LOOP_DEVICE` |
| `TEST_IMAGE_FILE` | `/tmp/polarfs_disk.img` | Backing image file |
| `TEST_IMAGE_SIZE_GB` | 10 | Image size in GB |
| `BINDIR` | `../../bin` | Directory containing `pfs` and `pfs_lease_hold` binaries |
| `LEASE_TEST_FAIL_FAST` | 0 | Set to 1 to stop on first group failure |
| `REFUSE_BUDGET` | `LEASE_TEST_DURATION + LEASE_TEST_CLOCK_SKEW + 21` | Seconds `expect_mount_refused` waits for a mount to be refused |
| `RACE_ROUNDS` | 5 | Rounds a concurrent-mount race is rerun until one host wins (TC-M2, TC-F4, TC-G4) |
| `HOLDER_EXTRA_BUDGET` | 0 | Extra seconds `start_rw_holder` waits, for modes that slow the mount down on purpose |

### Test groups

| Group | Script | Description |
|-------|--------|-------------|
| A | `tc-a-mutual-exclusion.sh` | Basic RW mutual exclusion: second host blocked by live holder |
| B | `tc-b-crash-recovery.sh` | Crash recovery: lease expires after simulated crash, new host acquires |
| C | `tc-c-ro-isolation.sh` | RO mounts are not blocked by RW lease; multiple RO mounts coexist |
| D | `tc-d-generation.sh` | Generation counter increments after crash, resets after clean unmount |
| E | `tc-e-renewal.sh` | Lease renewal keeps holder alive; other hosts see advancing timestamp |
| F | `tc-f-promotion.sh` | RO-to-RW promotion by a separate RW mount (`pfs_lease_hold rw` holders; `pfs touch` only as a probe); concurrent promotions have at most one winner per round, rerun until one wins (TC-F4) |
| G | `tc-g-remount.sh` | Live RO→RW promotion via `pfs_remount_rw`; EBUSY recovery; RW→RO demotion; concurrent promotions as in Group F, losers stay alive with `EBUSY` (TC-G4); a restored RO mount keeps following the journal while idle (TC-G9); a failed orphan reclaim gives the lease back (TC-G10) |
| H | `tc-h-config.sh` | Custom `paxos_lease_duration` via config file; duration affects wait time |
| I | `tc-i-corruption.sh` | Bad sector handling: unchanging corrupt sectors waited out (TC-I1/I2); live holder read back corrupt or unreadable refused (TC-I3/I4); sector staying unreadable refused (TC-I5); corrupt bytes changing just before the window ends, after a slow first read or an unreadable spell (TC-I6/I7); dead writer behind a first read slower than a whole window (TC-I8) |
| J | `tc-j-self-heal.sh` | `pfs_rw_lease_renew` self-heal: log thread repairs corrupt own sector |
| K | `tc-k-wait-check.sh` | `wait_and_check` sub-paths: ts-advance fast detection, expiry, clean release |
| L | `tc-l-wait-check-edge.sh` | Multi-blocker edge cases: multiple stale RW records from successive crashes, freshest-blocker optimization |
| M | `tc-m-ballot.sh` | Ballot-based acquisition: stale prepares, concurrent races with at most one winner (TC-M2), late higher-ballot host cannot take over a holder (TC-M5), host stalled or suspended between verify and acquire gives up (TC-M6/M9), holder clock ahead of or behind the reader (TC-M7/M8) |
| N | `tc-n-watchdog.sh` | Kill timer: stalled holder killed by SIGKILL and its lease taken over (TC-N1/N2); RW mount or promotion refused when the timer cannot be created or armed (TC-N3/N4, TC-N6/N7); holder killed at the original deadline when renewals cannot re-arm it (TC-N5) |
| O | `tc-o-refcount.sh` | pfsd multi-client mount refcounts and host_id transfer on release |
| P | `tc-p-fscp-reset.sh` | `fscp` and chunk backup/restore clear copied host records on the destination only; host restarts at generation 1; restore with a corrupt leader record fails |

### Running a single group

```bash
sudo BINDIR=./bin LEASE_TEST_DURATION=5 bash test/lease/tc-a-mutual-exclusion.sh
```

### Prerequisites

- Root privileges (loop device management, `/var/run/pfs` access)
- Built `pfs` and `pfs_lease_hold` binaries in `$BINDIR`
- No pfsd running on the test loop device
