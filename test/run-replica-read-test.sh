#!/bin/bash
# Exercise both mount flags and journal probe modes. The test mounts
# libpfs in two processes of its own. Extra arguments go to gtest.
set -euo pipefail
# Use the disposable loop device formatted by test/run.sh.
TEST_PBD="${TEST_LOOP_DEVICE_NAME:?Run from test/run.sh on its fresh loop device}"
BINDIR="${BINDIR:-$(dirname "$0")/../bin}"
PFS_CONFIG_PATH=$(mktemp "${TMPDIR:-/var/tmp}/replica-read.XXXXXXXX")
export PFS_CONFIG_PATH
trap 'rm -f -- "$PFS_CONFIG_PATH"' EXIT
rc=0
for skip in 1 0; do
    for daemon in 0 1; do
        echo "== log_skip_journal_probe=$skip TEST_DAEMON_READS=$daemon"
        # Keep periodic polls out of the replica's I/O and reply counts.
        # Leave freed blocks available for the same-address reuse test.
        printf '[pfs]\npoll_interval=3600\ndiscard_interval=3600\nlog_skip_journal_probe=%d\n' \
            "$skip" >"$PFS_CONFIG_PATH"
        TEST_DAEMON_READS=$daemon timeout 300 \
            "$BINDIR/pfs_replica_read_test" disk "$TEST_PBD" \
            "$@" || rc=1
    done
done
exit "$rc"
