# PolarFS Internals

Developer notes on how PolarFS is implemented, for people working on the
code. They refer to source files and functions, and change with the code.
For using PolarFS, see the [documentation index](../README.md).

- [Client–Daemon IPC](ipc.md): how libpfsd clients and `pfsdaemon` exchange
  requests through shared memory, and the history of the mechanism.
- [Cross-Host RW Lease](rw-lease-internals.md): the on-disk format, the
  protocol, the watchdog, and the test suite.
- [Logging and Tracing](logging.md): where log output comes from and goes,
  and why some of it can't be configured.
- [Space Management](space-management.md): how allocation metadata is stored
  and updated, and what happens when files grow, shrink or are deleted.
