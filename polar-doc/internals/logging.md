# Logging and Tracing — Developer Reference

This document describes how PolarFS produces log output at the source level.
For the operator view — where the files are and what can be configured — see
[Monitoring and Logging](../monitoring.md#logs).

## Overview

There are two unrelated logging facilities in the source tree, and confusing
them is the usual reason `trace_plevel` "does not work":

| Facility | Implemented in | Used by | Level-filtered |
|----------|----------------|---------|----------------|
| libpfs trace API | `src/pfs_core/pfs_trace.{h,cc}` | libpfs itself (mount, log, meta, devio, …) | yes, via `trace_plevel` |
| libpfsd SDK log macros | `src/pfsd/pfsd_common.h` | libpfsd client code (`pfsd_sdk*.cc`, `src/ipc/*.h`) | **no** |

Both eventually write to `stderr` of the calling process. What differs is
where that `stderr` points and whether a level check happens first.

## libpfs trace API

### Levels

Defined in `pfs_trace.h`:

| Value | Constant | Tag printed |
|-------|----------|-------------|
| 0 | `PFS_TRACE_OFF` | — |
| 1 | `PFS_TRACE_ERROR` | `ERR` |
| 2 | `PFS_TRACE_WARN` | `WRN` |
| 3 | `PFS_TRACE_INFO` | `INF` |
| 4 | `PFS_TRACE_DBG` | `DBG` |
| 5 | `PFS_TRACE_VERB` | (falls through to `UNKNOWN` in `pfs_trace_levelname`) |

The threshold lives in a single process-global:

```cpp
int64_t trace_plevel = PFS_TRACE_INFO;
PFS_OPTION_REG(trace_plevel, pfs_check_ival_trace_level);
```

`PFS_OPTION_REG` registers it in the `_pfsopt` linker set, which is what makes
it settable from `polarfs.conf` and from `pfsadm config`. The validator
`pfs_check_ival_trace_level` accepts 0 through 5 and rejects anything else.

### Call macros

`pfs_itrace()`, `pfs_etrace()`, `pfs_dbgtrace()` and the generic
`pfs_trace(level, force, …)` all test `level <= trace_plevel` inline before
calling `pfs_vtrace()`, so a suppressed trace costs one comparison and does not
evaluate its arguments.

`pfs_verbtrace()` works differently: it checks a per-call-site `tracectl_t`
record (`_tc.tc_enable`) instead of `trace_plevel`, and passes `force = true`.
These are the call sites that `pfsadm trace` toggles (see
[Runtime trace administration](#runtime-trace-administration)).

### `pfs_vtrace` and the trace ring buffer

`pfs_vtrace` in `pfs_trace.cc` formats into a slot of a static ring buffer:

```cpp
#define PFS_TRACE_LEN   1024
#define PFS_TRACE_NUM   16384   /* must be power of 2 */
static pfs_tracebuf_t   pfs_trace_buf[PFS_TRACE_NUM];
static uint64_t         pfs_trace_idx = 0;
```

The slot is claimed with an atomic `__atomic_fetch_add` on `pfs_trace_idx`
masked to `PFS_TRACE_NUM - 1`, so formatting is lock-free but a slot can in
principle be reused while still in use if 16384 traces are emitted
concurrently. Lines longer than 1024 bytes are truncated.

The buffer is a 16 MiB static array and is never read back by any code — but
because slot contents are not cleared, the last ~16384 trace lines are
recoverable from a core dump.

The emitted prefix is:

```
[PFS_LOG] Sep12 18:25:28.123456 M9876.543210 INF [4242] <message>
```

which is, in order: wall-clock time (`gettimeofday` + `localtime_r`), a
`CLOCK_MONOTONIC` stamp prefixed with `M`, the level tag, and the thread id
from `syscall(SYS_gettid)`. `errno` is saved and restored around the whole
function, so tracing never clobbers a pending error code.

Dispatch at the end of `pfs_vtrace` is the hook point for the two
destinations:

```cpp
if (pfs_log_functor != NULL)
        pfs_log_functor(buf);
else
        fputs(buf, stderr);
```

## libpfsd SDK log macros

`PFSD_CLIENT_LOG` and `PFSD_CLIENT_ELOG`, both in `pfsd_common.h`, are
unconditional:

```cpp
#define PFSD_CLIENT_LOG(fmt, ...) do { \
        char _buf_[256]; \
        int _len_ = FormatTime(_buf_, sizeof(_buf_)); \
        fprintf(stderr, "[PFSD_SDK INF %.*s][%d]%s %d: " fmt "\n", \
            (_len_ > 0 ? _len_-1 : 0), _buf_, pfs_getpid(), __func__, __LINE__, ##__VA_ARGS__); \
} while(0)
```

There is no level parameter, no `trace_plevel` test, and the `INF` / `ERR` tag
is a string literal baked into the format. Every call site writes. This is the
source of the `[PFSD_SDK INF …]` lines in client logs, and no configuration
can suppress them.

`pfsd_sdk.cc` alone has more than a dozen `PFSD_CLIENT_LOG` call sites on
ordinary paths (`open`, `truncate`, `unlink`, `mkdir`, `rmdir`, mount and
umount), and `src/ipc/client.h` adds more per connection and per buffer
exchange.

Not to be confused with pfsd's own `pfsd_info()` / `pfsd_error()` macros in
`pfsd_zlog.h`, which go to zlog and *do* respect a level: `CHKSVR_LOG_LEVEL`,
compared at compile time (default `CHKSVR_LOG_LEVEL_INFO`, so `pfsd_debug()`
is compiled out entirely).

## Destination 1: pfsd, via zlog

`pfsd_main.cc` sets this up before starting workers:

```cpp
setenv("PFSD_PBDNAME", pbdname, 1);
snprintf(logdir, PFS_MAX_PATHLEN-1, "/var/log/pfsd-%s", pbdname);
mkdir(logdir, 0777);
int rv = LogInit(g_option.o_log_cfg, (char *)"pfsd_cat");
...
original_zlog_cat = zlog_get_category("original_cat");
pfs_log_functor = wrapper_zlog;
```

Three things worth noting:

1. The PBD name reaches the logger through the `PFSD_PBDNAME` **environment
   variable**, because `pfsd_logger.conf` references it as `%E(PFSD_PBDNAME)`
   in the file path. The directory is created by `pfsd`, not by zlog.
2. `g_option.o_log_cfg` defaults to `"pfsd_logger.conf"` (set in
   `pfsd_option.cc`), i.e. a *relative* path, resolved against pfsd's working
   directory. The `-c` flag overrides it.
3. Assigning `pfs_log_functor = wrapper_zlog` is what redirects **libpfs**
   traces into zlog. `wrapper_zlog` (`pfsd_zlog.h`) re-emits the
   already-formatted libpfs line into the `original_cat` category at
   `ZLOG_LEVEL_INFO`, which is why libpfs traces in `pfsd.log` carry their own
   `[PFS_LOG] … INF/ERR …` prefix regardless of the zlog level. The
   `original_cat` rule uses the `trace` format (`"%m%n"`, message only) to
   avoid double-stamping.

Shipped rules in `conf/pfsd_logger.conf`:

```
pfsd_cat.*    "/var/log/pfsd-%E(PFSD_PBDNAME)/pfsd.log", 100MB * 10 ~ "…/pfsd.log.#r";simple
original_cat.* "/var/log/pfsd-%E(PFSD_PBDNAME)/pfsd.log", 100MB * 10 ~ "…/pfsd.log.#r";trace
```

If `zlog_get_category("original_cat")` fails, the code falls back to
`pfsd_cat`, which would apply the `simple` format and double-stamp every
libpfs line.

Because `pfsd` reaches libpfs through `pfs_mount()` (via
`pfs_mount_acquire()`), it *does* load `polarfs.conf`, so `trace_plevel`
filters these traces — both from the file at mount time and from
`pfsadm config -s <pbdname> trace_plevel <n>` at runtime.

## Destination 2: clients, via `stderr` redirect

Two functions open the hard-coded client log and `dup2()` it over fd 2, and
neither runs unless the `MNTFLG_TOOL` / `PFS_TOOL` mount flag is set.

### libpfsd path — `pfsd_sdk_init()`

In `pfsd_sdk.cc`, early in SDK init, before any IPC setup:

```cpp
if (flags & MNTFLG_TOOL) {
        char logfile[1024] = "";
        (void)snprintf(logfile, sizeof(logfile), "/var/log/pfs-%s.log", pbdname);
        int fd = open(logfile, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0666);
        ...
        dup2(fd, STDERR_FILENO);
        chmod(logfile, 0666);
        close(fd);
}
```

### libpfs path — `pfs_trace_redirect()`

In `pfs_trace.cc`, called from `pfs_mount()`. Same filename, same
`dup2`-over-`stderr` approach, but with a 128-byte path buffer instead of
1024 — long PBD names hit the `log file name too long, truncated` warning and
the redirect is skipped.

### Consequences

- The path is a `snprintf` format string in two places. It is not read from
  any config file and not overridable by an environment variable.
- Since the mechanism is `dup2` over fd 2, *everything* the process writes to
  `stderr` lands in that file — libpfs traces, SDK macros, and any stray
  `fprintf(stderr, …)` on error paths.
- The file is opened `O_APPEND` and `chmod`-ed to `0666` on every tool
  invocation. Nothing rotates or truncates it.
- Without `MNTFLG_TOOL` there is no redirect at all. PolarDB and `pfs-fuse`
  both call `pfsd_mount()` without that flag, so their PolarFS output stays on
  their own inherited `stderr`.

## Why `trace_plevel` never reaches libpfsd clients

`pfs_option_init()` (`pfs_option.cc`) is the only caller of
`pfs_config_load()` for the file-based path, and it is itself called from
exactly one place — `pfs_mount()`:

```cpp
if (flags & MNTFLG_TOOL)
        pfs_trace_redirect(pbdname, 0);

pfs_itrace("before mount, PBD(%s), hostid(%d), flags(0x%x)\n", …);

/* init pfs config: PFS_CONFIG_PATH env overrides default /etc/polarfs.conf */
if (pfs_option_init(getenv("PFS_CONFIG_PATH")) != CONFIG_OK)
```

Two independent problems follow.

**A client that mounts through pfsd never calls `pfs_mount()`.** The chain is
`pfsd_mount()` → `pfsd_sdk_init()`, which does the log redirect but no option
loading. `trace_plevel` therefore keeps its static initialiser value of
`PFS_TRACE_INFO` (3) in that process for its whole lifetime, and no amount of
editing `polarfs.conf` or restarting `pfsdaemon` changes it. `pfsadm` does not
help either — it talks to the daemon's admin socket, and the client process has
no admin socket of its own.

**Even on the in-process path, the redirect precedes the config load.** As the
excerpt above shows, two traces are emitted against the default threshold
before the file is read: the `host %d redirect trace to %s` line that
`pfs_trace_redirect()` itself logs on success, and the `before mount, PBD…`
line immediately after it. Everything from `pfs_option_init()` onwards honours
the configured level.

A third, subtler case: `pfs_mount_ex()` (`cmd_mount.cc`) tries `pfsd_mount()`
first and falls back to `pfs_mount()` when pfsd is unreachable. In that
fallback the `PFSD_CLIENT_*` lines from the failed attempt are already in the
log before `trace_plevel` is ever applied.

### What a fix would involve

- Call `pfs_option_init()` early in `pfsd_sdk_init()` so client processes pick
  up the file. (Options are process-global, so this is otherwise harmless.)
- Give `PFSD_CLIENT_LOG` / `PFSD_CLIENT_ELOG` a level and test it, mapping
  them onto `PFS_TRACE_INFO` / `PFS_TRACE_ERROR`.
- Move the `pfs_trace_redirect()` call in `pfs_mount()` to after
  `pfs_option_init()`, or make the log path itself configurable.

## Which mount path a `pfs` subcommand takes

The `pfs` utility registers each subcommand with `PFSCMD_INFO` in
`src/pfs_tools/`, and `main()` in `cmd_pfs.cc` picks the mount path from the
`cmd_flags` field:

| Flag | Mount call | Examples |
|------|------------|----------|
| `CMDF_MOUNT_EX` | `pfs_mount_ex()` — pfsd when `enable_pfsd != 0`, else in-process | `ls`, `tree`, `stat`, `touch`, `read`, `write`, `tail`, `truncate`, `fallocate`, `mkdir`, `rmdir`, `rm`, `rename` |
| `CMDF_MOUNT` | `pfs_mount()` — always in-process libpfs | `du`, `info`, `map`, `lease`, `usedinfo`, `flushlog`, `dumple` |
| (own call) | `pfs_mount()` from the command body | `mkfs`, `chunk`, `fscp`, `fstrim`, `cp`, `dumpfs` |

`enable_pfsd` defaults to `1` (`getopt_common()` in `cmd_pfs.cc`) and is
overridden by `-E <0|1>`. So `pfs ls` goes through pfsd and gets no
config-driven filtering, while `pfs -E 0 ls` and `pfs du` mount libpfs
in-process and do (modulo the ordering caveat above).

## Runtime trace administration

Per-call-site `pfs_verbtrace()` points are collected into the `_tracectl`
linker set via `DATA_SET_ATTR(_tracectl)`. `pfs_trace.cc` defines a
`dummy_tracectl` purely so the section exists even in a translation unit with
no real call sites.

`pfsadm trace` reaches them over the daemon's admin socket:

| Operation | Handler | Effect |
|-----------|---------|--------|
| list | `pfs_trace_list` | walks `_tracectl`, prints func/file/line/level/enabled/format |
| set | `pfs_trace_set` | sets `tc_enable` on every record matching file and line |

Both live in `pfs_trace.cc` and accept `*` for file and `0` for line as
wildcards. Since this is an admin-socket operation it only ever affects the
`pfsd` process.

## Trace counters (`src/trace`)

`src/trace/include/trace_type.h` defines roughly 150 statistical counters, and
`trace_pfs_ctx.h` defines the macros that would record them:
`PFS_INC_COUNTER`, `PFS_STAT_BANDWIDTH`, `PFS_STAT_LATENCY*`, plus
`pfs_trace_ctx_init` / `pfs_trace_ctx_stop`.

All of them are compiled out. Each macro has two definitions guarded by
`#if defined(PFS_TRACE_ENABLE)`, and `PFS_TRACE_ENABLE` is **not defined
anywhere** in the tree, so the `#else` branch wins and every macro expands to
`do { } while (0)`.

Defining `PFS_TRACE_ENABLE` would not be enough to switch the counters on,
though. The other branch calls `polar_stat()` and `polar_stat_latency()`, and
PolarFS contains no implementation of either, so the build would then fail at
link time with undefined references.

Consequences visible elsewhere:

- Counters such as `STAT_PFS_UnAligned_R_4K`, incremented on the
  read-on-write path, are never actually recorded.
- The `pfs_trace_ctx_init(server_id, …)` call in `pfs_mount()` is a no-op.
  `server_id` is declared weak in libpfs
  (`unsigned int __attribute__((weak)) server_id = 1984;` in `pfs_mount.cc`)
  and overridden by pfsd's real definition in `pfsd_option.cc`, which the `-e`
  flag sets. Since its only consumer is the no-op macro, `-e` currently has no
  effect on log or trace output beyond one `option server id %u` line printed
  at startup.
- The separate `PFS_SetTraceid` request-tracing macro depends on
  `PFS_TRACEPOINT_ENABLE`, also never defined.

The mount-level statistics that *do* work (`pfsadm mountstat`, `pfsadm iostat`)
are a different subsystem — see `pfs_stat.cc` and the `mountstat_enable` /
`devstat_enable` options.

## Code paths

| Symbol | File | Description |
|--------|------|-------------|
| `trace_plevel` | `pfs_trace.cc` | Global level threshold, registered as an option right where it is defined |
| `pfs_check_ival_trace_level` | `pfs_trace.cc` | Validator, accepts 0–5 |
| `pfs_trace_redirect` | `pfs_trace.cc` | Opens `/var/log/pfs-<pbd>.log`, `dup2` over `stderr` (128-byte path buffer) |
| `pfs_vtrace` | `pfs_trace.cc` | Formats into the ring buffer, dispatches to `pfs_log_functor` or `stderr` |
| `pfs_log_functor` | `pfs_trace.cc` | Hook, `NULL` by default |
| `pfs_trace_list` / `pfs_trace_set` | `pfs_trace.cc` | `pfsadm trace` handlers over the `_tracectl` linker set |
| `pfs_mount` | `pfs_mount.cc` | Calls `pfs_trace_redirect`, then `pfs_option_init` |
| `pfs_option_init` | `pfs_option.cc` | Only file-based config loader; called from `pfs_mount` only |
| `pfs_option_reload` | `pfs_option.cc` | `pfsadm config -r`; hard-codes `DEFAULT_CONFIG_PATH` |
| `pfs_config_load` | `pfs_config.cc` | INI parser |
| `pfsd_sdk_init` | `pfsd_sdk.cc` | Client-side log redirect; no option loading |
| `PFSD_CLIENT_LOG` / `PFSD_CLIENT_ELOG` | `pfsd_common.h` | Unconditional `fprintf` to `stderr`, hard-coded `INF` / `ERR` |
| `LogInit` / `wrapper_zlog` | `pfsd_zlog.h` | zlog init; libpfs-trace-to-zlog bridge |
| pfsd log setup | `pfsd_main.cc` | `PFSD_PBDNAME` env, `mkdir` of log dir, `LogInit`, functor assignment |
| `pfs_mount_ex` | `cmd_mount.cc` | pfsd-first with in-process fallback |
| `pfs_trace_ctx_init` / `PFS_INC_COUNTER` | `trace_pfs_ctx.h` | No-ops; `PFS_TRACE_ENABLE` undefined |

## Known limitations

1. Client log path is hard-coded in two places and duplicated as a literal.
2. Client log verbosity is unconfigurable; SDK macros ignore `trace_plevel`.
3. Client log is never rotated, unlike pfsd's zlog output.
4. `trace_plevel` is applied after the redirect in `pfs_mount()`, so the first
   two traces of a mount always use the default level.
5. `pfs_option_reload` ignores `PFS_CONFIG_PATH`, so a process started with a
   non-default config reloads from `/etc/polarfs.conf` instead.
6. The 16 MiB trace ring buffer is linked into every process using libpfs and
   is never read.
7. Trace counters in `src/trace` are dead code: the recording macros are
   compiled out unconditionally, and nothing in the tree enables them.
