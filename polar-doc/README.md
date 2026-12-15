# Awide PolarFS Documentation

Awide PolarFS is a user-space file system that lets several hosts share one
block device, with one host writing and the others reading. It is the
storage layer of [Awide Polar](https://github.com/awide-labs/polar).

## Getting started

- [Overview](overview.md): what PolarFS is, key concepts, components and
  limitations.
- [Quick Start](quickstart.md): build, install, format a disk and work with
  files on a single host.

## Using PolarFS

- [Usage Examples](usage.md): host IDs, sharing a disk between hosts,
  failover, growing a disk, copies and backups.
- [Configuration](configuration.md): the configuration file, runtime changes,
  and the command-line options of `pfsdaemon` and `pfs`.
- [RW Lease](rw-lease.md): how PolarFS keeps a second host from writing,
  deployment requirements, and troubleshooting.
- [Monitoring and Logging](monitoring.md): `pfsadm`, statistics and logs.
- [FUSE](fuse.md): mounting a disk as a regular directory.

## Reference

- [`pfs` Tool Reference](tools.md): every `pfs` command and its options.
- [Application API](api.md): using PolarFS from a program with libpfsd.
- [Architecture](architecture.md): components, data path, metadata journal,
  data layout and I/O behaviour.

## Internals

[Developer notes](internals/README.md) on the implementation, for people
working on PolarFS itself.
