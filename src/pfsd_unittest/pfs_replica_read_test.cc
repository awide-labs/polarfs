/*
 * pfs_replica_read_test — a read on a read-only mount must see every
 * write that another host completed before the read started.
 *
 * Usage:
 *   pfs_replica_read_test <cluster> <pbdname> [gtest flags]
 *
 * A child process mounts the PBD read-write as host 1 and writes on
 * request; this process mounts it read-only as host 2. Links libpfs_test:
 * a hook parks one thread of the replica inside a race window, the writer
 * then completes a first write to a new block, and a second thread reads
 * that block. The block was a hole, so a read that maps it by old metadata
 * returns zeros. No case depends on timing to pass.
 *
 *   FetchedNotApplied  a thread has fetched the log entries of the write
 *                      and has not applied them yet.
 *   LateCommit         the same, but the block read is written by a later
 *                      transaction than those fetched.
 *   OldHeaderRead      a thread read the log header before the write and
 *                      has not used the result yet.
 *   TrimmedJournal     mount after the writer trimmed all log entries.
 *   TruncateDuringCheck  replay invalidates a cached mapping while a
 *                      reader is checking the header.
 *
 * The test runner checks both journal probe modes with and without
 * the daemon mount flag. Group tests assign worker IDs explicitly.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "pfs_impl.h"
#include "pfs_api.h"
#include "pfs_devio.h"
#include "pfs_inode.h"
#include "pfs_log.h"
#include "pfs_meta.h"
#include "pfs_mount.h"
#include "pfs_option.h"
#include "pfs_tls.h"

static const off_t BLK = 4 << 20;	/* PFS block size */
static const size_t IOSZ = 8192;
static const size_t MAX_OVERLAP = 1U << 20;
static const int NBLKS = 512;
static const int FILL_BLOCK = NBLKS;	/* add to a block number for scan data */
static const int CUT_BLOCK = 2 * NBLKS;	/* truncate after the block's first page */
static const int TRUNCATE = -1, EXTEND = -2, FLUSH = -3, OTHER_FILE = -4;
static const auto WAIT = std::chrono::seconds(20);
/* how long a reader gets to return stale data while the other is parked */
static const auto PROBE = std::chrono::seconds(2);

static int g_req = -1, g_rsp = -1;	/* pipes to the writer */
static const char *g_cluster, *g_pbd;
static std::string g_path;
static int g_fd = -1;
static int g_next_blk = 1;
static int g_mount_flags = PFS_RD;

/* ------------------------------------------------------------------ */
/* The writer process.                                                */

struct WriterRequest {
	int blk;
	uint64_t reuse_btno;
};

static int
writer_main(const char *cluster, const char *pbd, int req, int rsp)
{
	int rv, fd = -1;

	rv = pfs_mount(cluster, pbd, 1, PFS_RDWR);
	if (rv == 0) {
		pfs_unlink(g_path.c_str());
		fd = pfs_open(g_path.c_str(), O_CREAT | O_RDWR, 0644);
		/* as XLogFileInit does with wal_init_zero = off */
		if (fd < 0 ||
		    pfs_pwrite(fd, "", 1, NBLKS * BLK - 1) != 1)
			rv = -1;
	}
	if (write(rsp, &rv, sizeof(rv)) != sizeof(rv) || rv != 0)
		return 1;

	WriterRequest request;
	while (read(req, &request, sizeof(request)) == sizeof(request)) {
		int blk = request.blk;
		if (blk == FLUSH) {
			auto mnt = pfs_get_mount(pbd);
			rv = pfs_mount_flush(mnt);
			pfs_put_mount(mnt);
		} else if (blk == OTHER_FILE) {
			auto other = g_path + ".other";
			int otherfd = pfs_open(other.c_str(),
			    O_CREAT | O_EXCL | O_RDWR, 0644);
			rv = otherfd < 0 ? -1 : pfs_close(otherfd);
			if (rv == 0)
				rv = pfs_unlink(other.c_str());
		} else if (blk == TRUNCATE || blk == EXTEND)
			rv = pfs_ftruncate(fd, blk == TRUNCATE ? 0 : NBLKS * BLK);
		else if (blk >= CUT_BLOCK)
			rv = pfs_ftruncate(fd, (blk - CUT_BLOCK) * BLK + IOSZ);
		else if (blk >= FILL_BLOCK) {
			blk -= FILL_BLOCK;
			std::vector<char> b(BLK);
			for (off_t i = 0; i < BLK; i += IOSZ)
				memset(b.data() + i, 'a' + (blk + i / IOSZ) % 26, IOSZ);
			pfs_test_reuse_btno = request.reuse_btno;
			rv = pfs_pwrite(fd, b.data(), BLK, blk * BLK) == BLK ? 0 : -1;
			pfs_test_reuse_btno = INVALID_BTNO;
		} else {
			std::vector<char> b(IOSZ, 'w');
			rv = pfs_pwrite(fd, b.data(), IOSZ, blk * BLK) ==
			    (ssize_t)IOSZ ? 0 : -1;
		}
		if (write(rsp, &rv, sizeof(rv)) != sizeof(rv))
			return 1;
	}
	pfs_close(fd);
	pfs_unlink(g_path.c_str());
	pfs_umount(pbd);
	return 0;
}

/* Send a block number or command to the writer and wait for completion.
 * Only FILL_BLOCK accepts a specific freed block tag for reuse. */
static bool
remote_write(int blk, uint64_t reuse_btno = INVALID_BTNO)
{
	if (reuse_btno != INVALID_BTNO && (blk < FILL_BLOCK || blk >= CUT_BLOCK))
		return false;
	WriterRequest request{blk, reuse_btno};
	int rv = -1;

	return write(g_req, &request, sizeof(request)) == sizeof(request) &&
	    read(g_rsp, &rv, sizeof(rv)) == sizeof(rv) && rv == 0;
}

/* ------------------------------------------------------------------ */
/* Parks the first thread that reaches a hook after arm().             */

struct Gate {
	std::mutex mu;
	std::condition_variable cv;
	bool armed = false, parked = false;

	void
	arm()
	{
		std::lock_guard<std::mutex> lk(mu);
		armed = true;
		parked = false;
	}
	void
	hook()
	{
		std::unique_lock<std::mutex> lk(mu);

		if (!armed || parked)
			return;
		parked = true;
		cv.notify_all();
		cv.wait_for(lk, 3 * WAIT, [this] { return !armed; });
	}
	bool
	wait_parked()
	{
		std::unique_lock<std::mutex> lk(mu);

		return cv.wait_for(lk, WAIT, [this] { return parked; });
	}
	void
	release()
	{
		std::lock_guard<std::mutex> lk(mu);
		armed = false;
		cv.notify_all();
	}
};

static Gate g_replay, g_header, g_submitted;
static std::atomic<uint64_t> g_joins{0};

/* Wait for all readers to join before letting the log thread take its
 * next batch, or for a reply while the reader is still parked. */
static bool
wait_for_count(const std::atomic<uint64_t> &counter, uint64_t target)
{
	auto end = std::chrono::steady_clock::now() + WAIT;
	while (counter.load() < target && std::chrono::steady_clock::now() < end)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	return counter.load() == target;
}

/* First byte of block blk as this host sees it, or -1. */
static int
local_read(int blk)
{
	std::vector<char> b(IOSZ, 'x');

	if (pfs_pread(g_fd, b.data(), IOSZ, blk * BLK) != (ssize_t)IOSZ)
		return -1;
	for (char c : b)
		if (c != b[0])
			return -1;
	return (unsigned char)b[0];
}

class ReplicaRead : public ::testing::Test {
public:
	void
	SetUp() override
	{
		ASSERT_LE(g_next_blk + 1, NBLKS - 1);
		/* the replica is up to date, and the blocks are holes */
		ASSERT_EQ(local_read(g_next_blk), 0);
		ASSERT_EQ(local_read(g_next_blk + 1), 0);
	}
	void
	TearDown() override
	{
		g_replay.release();
		g_header.release();
		g_submitted.release();
		g_next_blk += 2;
	}
	/*
	 * Read blk while the other thread is parked at gate, then release
	 * it. The read may wait for it; it may not return old data.
	 */
	void
	check_read(Gate &gate, int blk)
	{
		auto r = std::async(std::launch::async, local_read, blk);
		bool early = r.wait_for(PROBE) == std::future_status::ready;

		gate.release();
		ASSERT_EQ(r.wait_for(WAIT), std::future_status::ready);
		EXPECT_EQ(r.get(), 'w') << "the replica read "
		    "old data after the write completed ("
		    << (early ? "without waiting" : "after waiting") << ")";
		EXPECT_EQ(local_read(blk), 'w') << "a later read";
	}
};

TEST_F(ReplicaRead, NoPark)
{
	for (int i = 0; i < 2; i++) {
		ASSERT_TRUE(remote_write(g_next_blk + i));
		EXPECT_EQ(local_read(g_next_blk + i), 'w');
		/* Read again with the mapping already cached. */
		EXPECT_EQ(local_read(g_next_blk + i), 'w');
	}
}

TEST_F(ReplicaRead, OneHeaderPerPoll)
{
	/* The first read finds a hole locally. The second can overlap data
	 * I/O with its check. Both must replay with just one header read. */
	for (int i = 0; i < 2; ++i) {
		ASSERT_TRUE(remote_write(g_next_blk + i));
		auto before = pfs_test_leader_reads.load();
		EXPECT_EQ(local_read(g_next_blk), 'w');
		EXPECT_EQ(pfs_test_leader_reads.load() - before, 1U);
	}
	EXPECT_EQ(local_read(g_next_blk + 1), 'w');
}

TEST_F(ReplicaRead, ReuseDataAfterPoll)
{
	int blk = g_next_blk;
	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');

	/* Only the reader's I/O is counted. The log thread scans the journal. */
	ASSERT_TRUE(remote_write(OTHER_FILE));
	auto before = pfs_test_pread_count;
	EXPECT_EQ(local_read(blk), 'w');
	EXPECT_EQ(pfs_test_pread_count - before, 1U) << "one page";

	/* Allocating the next block also relinks the old tail's block tag.
	 * Neither change affects the page we read. */
	ASSERT_TRUE(remote_write(blk + 1));
	before = pfs_test_pread_count;
	EXPECT_EQ(local_read(blk), 'w');
	EXPECT_EQ(pfs_test_pread_count - before, 1U);

	/* Request the same tag explicitly. Other freed blocks can be ready.
	 * The second fmap must wait until after the read, since it polls. */
	fmap_entry_t map{};
	map.f_off = (blk + 1) * BLK;
	ASSERT_EQ(pfs_fmap(g_fd, &map, 1), 0);
	const auto original = map.f_blkno;
	ASSERT_GT(original, 0);
	ASSERT_GT(map.f_btno, 0);
	ASSERT_TRUE(remote_write(CUT_BLOCK + blk));
	ASSERT_TRUE(remote_write(EXTEND));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1, map.f_btno));
	auto joins = g_joins.load();
	before = pfs_test_pread_count;
	EXPECT_EQ(local_read(blk + 1), 'a' + (blk + 1) % 26);
	EXPECT_EQ(g_joins.load() - joins, 1U);
	EXPECT_EQ(pfs_test_pread_count - before, 2U);
	ASSERT_EQ(pfs_fmap(g_fd, &map, 1), 0);
	EXPECT_EQ(map.f_blkno, original);

	/* A truncate replayed by this poll must leave the caller's bytes alone. */
	ASSERT_TRUE(remote_write(TRUNCATE));
	std::vector<char> buf(IOSZ, 'x');
	EXPECT_EQ(pfs_pread(g_fd, buf.data(), IOSZ, blk * BLK), 0);
	EXPECT_EQ(buf, std::vector<char>(IOSZ, 'x'));
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, ReloadDuringRead)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');
	struct stat st;
	ASSERT_EQ(pfs_fstat(g_fd, &st), 0);

	/* Rebuild the index while a reader still holds its old mapping.
	 * The stale flag will already be clear when that reader resumes. */
	g_submitted.arm();
	auto reader = std::async(std::launch::async, [blk] {
		auto before = pfs_test_pread_count;
		EXPECT_EQ(local_read(blk), 'w');
		return pfs_test_pread_count - before;
	});
	EXPECT_TRUE(g_submitted.wait_parked());
	auto mnt = pfs_get_mount(g_pbd);
	pfs_inode_invalidate(st.st_ino, mnt);
	pfs_put_mount(mnt);
	EXPECT_EQ(local_read(blk), 'w');
	g_submitted.release();
	EXPECT_EQ(reader.get(), 2U);
}

TEST_F(ReplicaRead, ScanRevalidatesBothBlocks)
{
	const int blk = g_next_blk;
	const off_t start = (blk + 1) * BLK - IOSZ;
	std::vector<char> buf(3 * IOSZ, 'x');
	ASSERT_TRUE(remote_write(TRUNCATE));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1));
	ASSERT_EQ(local_read(blk), 'a' + blk % 26);

	/* Growing the file leaves both mappings intact. */
	ASSERT_TRUE(remote_write(EXTEND));
	auto joins = g_joins.load();
	auto reads = pfs_test_pread_count;
	ASSERT_EQ(pfs_pread(g_fd, buf.data(), buf.size(), start), (ssize_t)buf.size());
	EXPECT_EQ(g_joins.load() - joins, 1U);
	EXPECT_EQ(pfs_test_pread_count - reads, 2U);
	EXPECT_EQ(buf.front(), 'a' + (blk + BLK / IOSZ - 1) % 26);
	EXPECT_EQ(buf[IOSZ], 'a' + (blk + 1) % 26);
	EXPECT_EQ(buf.back(), 'a' + (blk + 2) % 26);

	/* Restore the same physical block, hole boundary and EOF before the
	 * poll. The second block's generation must still force a retry. */
	ASSERT_TRUE(remote_write(CUT_BLOCK + blk + 1));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1));
	ASSERT_TRUE(remote_write(EXTEND));
	joins = g_joins.load();
	reads = pfs_test_pread_count;
	ASSERT_EQ(pfs_pread(g_fd, buf.data(), buf.size(), start), (ssize_t)buf.size());
	EXPECT_EQ(g_joins.load() - joins, 1U);
	EXPECT_EQ(pfs_test_pread_count - reads, 4U);
	EXPECT_EQ(buf.back(), 'a' + (blk + 2) % 26);
}

TEST_F(ReplicaRead, ScanUsesOnePoll)
{
	const int blk = g_next_blk;
	/* Allocation order depends on which blocks earlier tests freed.
	 * Reuse two known tags in descending physical order so reading
	 * straight through the boundary cannot produce the right data. */
	ASSERT_TRUE(remote_write(blk));
	ASSERT_TRUE(remote_write(blk + 1));
	fmap_entry_t map[2]{};
	map[0].f_off = blk * BLK;
	map[1].f_off = (blk + 1) * BLK;
	ASSERT_EQ(pfs_fmap(g_fd, map, 2), 0);
	ASSERT_GT(map[0].f_btno, 0);
	ASSERT_GT(map[1].f_btno, 0);
	const int high = map[0].f_blkno > map[1].f_blkno ? 0 : 1;
	ASSERT_TRUE(remote_write(TRUNCATE));
	ASSERT_TRUE(remote_write(EXTEND));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk, map[high].f_btno));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1, map[1 - high].f_btno));
	ASSERT_EQ(pfs_fmap(g_fd, map, 2), 0);
	ASSERT_GT(map[0].f_blkno, map[1].f_blkno);
	ASSERT_GT(map[1].f_blkno, 0);

	/* All requests cross a block. One sector over 1 MiB must already
	 * take the poll-first path and leave the cached buffer alone. */
	char *cached = nullptr;
	for (size_t len : {2 * IOSZ, 16 * IOSZ, MAX_OVERLAP,
	    MAX_OVERLAP + PBD_SECTOR_SIZE, (size_t)BLK, 4 * IOSZ}) {
		off_t start = (blk + 1) * BLK - IOSZ;
		std::vector<char> buf(len, 'x');
		auto joins = g_joins.load();
		auto replies = pfs_test_poll_replies.load();
		auto reads = pfs_test_pread_count;
		ASSERT_EQ(pfs_pread(g_fd, buf.data(), len, start), (ssize_t)len);
		EXPECT_EQ(g_joins.load() - joins, len <= MAX_OVERLAP ? 1U : 0U);
		EXPECT_EQ(pfs_test_poll_replies.load() - replies, 1U);
		EXPECT_EQ(pfs_test_pread_count - reads, len / PFS_FRAG_SIZE + 1);
		auto tls = pfs_current_tls();
		if (len == MAX_OVERLAP) {
			cached = tls->tls_read_buf;
			ASSERT_NE(cached, nullptr);
		}
		if (cached) {
			EXPECT_EQ(tls->tls_read_capacity, MAX_OVERLAP);
			EXPECT_EQ(tls->tls_read_buf, cached);
		}
		for (size_t i = 0; i < len; i += IOSZ) {
			off_t pos = start + i;
			char expected = 'a' + (pos / BLK + pos % BLK / IOSZ) % 26;
			size_t n = std::min(IOSZ, len - i);
			ASSERT_EQ(std::string(buf.data() + i, n),
			    std::string(n, expected)) << "offset " << pos;
		}
	}
}

TEST_F(ReplicaRead, ScanHoleAndTruncate)
{
	const int blk = g_next_blk;
	const off_t start = (blk + 1) * BLK - IOSZ;
	std::vector<char> buf(16 * IOSZ, 'x');
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk));
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1));
	ASSERT_EQ(local_read(blk + 1), 'a' + (blk + 1) % 26);

	/* A cached mapping covers the request, but replay shortens the file
	 * in the second block. Do not copy any bytes beyond the new EOF. */
	ASSERT_TRUE(remote_write(CUT_BLOCK + blk + 1));
	auto joins = g_joins.load();
	auto replies = pfs_test_poll_replies.load();
	ASSERT_EQ(pfs_pread(g_fd, buf.data(), buf.size(), start), (ssize_t)(2 * IOSZ));
	EXPECT_EQ(g_joins.load() - joins, 1U);
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 1U);
	EXPECT_EQ(buf[IOSZ], 'a' + (blk + 1) % 26);
	EXPECT_EQ(std::vector<char>(buf.begin() + 2 * IOSZ, buf.end()),
	    std::vector<char>(buf.size() - 2 * IOSZ, 'x'));

	/* Re-extending leaves a hole in the second block. Even with the
	 * new size in cache, that hole must prevent speculative I/O. */
	ASSERT_TRUE(remote_write(EXTEND));
	ASSERT_EQ(local_read(blk + 1), 'a' + (blk + 1) % 26);
	joins = g_joins.load();
	ASSERT_EQ(pfs_pread(g_fd, buf.data(), buf.size(), start), (ssize_t)buf.size());
	EXPECT_EQ(g_joins.load(), joins);
	EXPECT_EQ(buf[IOSZ], 'a' + (blk + 1) % 26);
	EXPECT_EQ(buf[2 * IOSZ], 0);
	EXPECT_EQ(buf.back(), 0);

	ASSERT_TRUE(remote_write(FILL_BLOCK + blk + 1));
	ASSERT_EQ(local_read(blk + 1), 'a' + (blk + 1) % 26);
	ASSERT_TRUE(remote_write(TRUNCATE));
	buf.assign(MAX_OVERLAP, 'x');
	joins = g_joins.load();
	replies = pfs_test_poll_replies.load();
	EXPECT_EQ(pfs_pread(g_fd, buf.data(), buf.size(), start), 0);
	EXPECT_EQ(g_joins.load() - joins, 1U);
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 1U);
	EXPECT_EQ(buf, std::vector<char>(MAX_OVERLAP, 'x'));
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, TrimmedJournal)
{
	/* Mount with a nonzero head but no entries to replay. */
	ASSERT_TRUE(remote_write(g_next_blk));
	ASSERT_EQ(pfs_close(g_fd), 0);
	ASSERT_EQ(pfs_umount(g_pbd), 0);
	ASSERT_TRUE(remote_write(FLUSH));
	ASSERT_EQ(pfs_mount(g_cluster, g_pbd, 2, g_mount_flags), 0);

	g_fd = pfs_open(g_path.c_str(), O_RDONLY, 0);
	ASSERT_GE(g_fd, 0);
	EXPECT_EQ(local_read(g_next_blk), 'w');
}

TEST_F(ReplicaRead, TruncateDuringCheck)
{
	int blk = g_next_blk;
	std::vector<char> buf(IOSZ, 'x');

	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');

	/* Keep the old mapping in memory after the writer truncates. */
	g_replay.arm();
	ASSERT_TRUE(remote_write(TRUNCATE));
	std::thread replay([] {
		auto mnt = pfs_get_mount(g_pbd);
		ASSERT_NE(mnt, nullptr);
		EXPECT_EQ(pfs_mount_sync(mnt), 0);
		pfs_put_mount(mnt);
	});
	EXPECT_TRUE(g_replay.wait_parked());
	g_submitted.arm();
	std::thread reader([&] {
		EXPECT_EQ(pfs_pread(g_fd, buf.data(), IOSZ, blk * BLK), 0);
	});
	EXPECT_TRUE(g_submitted.wait_parked());
	/* Let replay invalidate the mapping before the reader takes its reply. */
	g_replay.release();
	replay.join();
	g_submitted.release();
	reader.join();
	EXPECT_EQ(buf, std::vector<char>(IOSZ, 'x')) << "EOF changed the buffer";
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, FetchedNotApplied)
{
	int blk = g_next_blk;

	/* The poll thread may be the one that fetches; it is all the same. */
	g_replay.arm();
	ASSERT_TRUE(remote_write(blk));
	std::thread a([&] { EXPECT_EQ(local_read(blk), 'w'); });
	bool parked = g_replay.wait_parked();
	EXPECT_TRUE(parked);
	if (parked)
		check_read(g_replay, blk);
	g_replay.release();
	a.join();
}

TEST_F(ReplicaRead, LateCommit)
{
	int blk = g_next_blk;

	g_replay.arm();
	ASSERT_TRUE(remote_write(blk));
	std::thread a([&] { EXPECT_EQ(local_read(blk), 'w'); });
	bool parked = g_replay.wait_parked();
	EXPECT_TRUE(parked);
	if (parked) {
		EXPECT_TRUE(remote_write(blk + 1));
		check_read(g_replay, blk + 1);
	}
	g_replay.release();
	a.join();
}

TEST_F(ReplicaRead, OldHeaderRead)
{
	int blk = g_next_blk;

	g_header.arm();
	std::thread a([&] { local_read(blk); });	/* may read either */
	bool parked = g_header.wait_parked();
	EXPECT_TRUE(parked);
	if (parked) {
		EXPECT_TRUE(remote_write(blk));
		check_read(g_header, blk);
	}
	g_header.release();
	a.join();
}

TEST_F(ReplicaRead, GroupClosesBeforeHeaderAndWaitsForReplay)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');

	/* Park the log thread just after sampling the old journal. The
	 * next readers still see a cached mapping, but the writer has
	 * already truncated the file before any of them start. */
	auto replies = pfs_test_poll_replies.load();
	auto joins = g_joins.load();
	g_header.arm();
	auto old = std::async(std::launch::async, [blk] {
		pfs_log_set_poll_worker(0);
		return local_read(blk);
	});
	EXPECT_TRUE(g_header.wait_parked());
	EXPECT_TRUE(remote_write(TRUNCATE));
	g_replay.arm();
	std::vector<std::future<ssize_t>> readers;
	for (int i = 0; i < 32; ++i) {
		readers.emplace_back(std::async(std::launch::async, [blk, i] {
			pfs_log_set_poll_worker(i);
			std::vector<char> buf(IOSZ, 'x');
			auto n = pfs_pread(g_fd, buf.data(), IOSZ, blk * BLK);
			EXPECT_EQ(buf, std::vector<char>(IOSZ, 'x'));
			return n;
		}));
	}
	EXPECT_TRUE(wait_for_count(g_joins, joins + 1 + readers.size()));
	g_header.release();
	EXPECT_TRUE(g_replay.wait_parked());
	for (auto &r : readers)
		EXPECT_EQ(r.wait_for(std::chrono::milliseconds(1)),
		    std::future_status::timeout);
	g_replay.release();
	old.get(); /* May observe either side of the truncate. */
	for (auto &r : readers)
		EXPECT_EQ(r.get(), 0);
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 9U); /* old + 8 groups */
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, NextHeaderOverlapsReplay)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(OTHER_FILE));
	auto mnt = pfs_get_mount(g_pbd);
	ASSERT_NE(mnt, nullptr);
	auto log = &mnt->mnt_log;
	auto reads = pfs_test_leader_reads.load();
	auto replies = pfs_test_poll_replies.load();
	auto joins = pfs_test_sync_joins.load();

	/* Queue a second poll after the first sample, before its replay. */
	g_header.arm();
	auto first = pfs_log_submit_poll(log);
	EXPECT_TRUE(g_header.wait_parked());
	bool probe = pfs_test_leader_reads.load() == reads;
	EXPECT_TRUE(remote_write(blk));
	auto second = std::async(std::launch::async, local_read, blk);
	EXPECT_TRUE(wait_for_count(pfs_test_sync_joins, joins + 1));
	g_replay.arm();
	g_header.release();
	EXPECT_TRUE(g_replay.wait_parked());
	/* With the optional journal probe, the second poll still waits.
	 * Otherwise its leader read must already have been submitted. */
	EXPECT_EQ(pfs_test_leader_reads.load() - reads, probe ? 1U : 2U);
	EXPECT_EQ(pfs_test_poll_replies.load(), replies);

	/* Freeze the second sample. The first poll has completed, but a
	 * reader arriving after another commit must get a third sample. */
	g_header.arm();
	g_replay.release();
	EXPECT_TRUE(g_header.wait_parked());
	EXPECT_EQ(pfs_test_poll_replies.load(), replies + 1);
	EXPECT_TRUE(remote_write(blk + 1));
	auto late = std::async(std::launch::async, local_read, blk + 1);
	EXPECT_TRUE(wait_for_count(pfs_test_sync_joins, joins + 2));
	g_header.release();
	EXPECT_EQ(pfs_log_wait_poll(first), 0);
	EXPECT_EQ(second.get(), 'w');
	EXPECT_EQ(late.get(), 'w');
	EXPECT_EQ(pfs_test_poll_replies.load(), replies + 3);
	EXPECT_EQ(pfs_test_leader_reads.load() - reads, probe ? 2U : 3U);
	pfs_put_mount(mnt);
}

/* Set the worker ID on a separate thread so it doesn't leak into other tests. */
static auto
submit_as_worker(pfs_log_t *log, unsigned worker)
{
	return std::async(std::launch::async, [log, worker] {
		pfs_log_set_poll_worker(worker);
		return pfs_log_submit_poll(log);
	}).get();
}

TEST_F(ReplicaRead, BadNextHeaderOnlyFailsNextGroups)
{
	ASSERT_TRUE(remote_write(g_next_blk));
	auto mnt = pfs_get_mount(g_pbd);
	ASSERT_NE(mnt, nullptr);
	auto log = &mnt->mnt_log;

	g_header.arm();
	auto first = pfs_log_submit_poll(log);
	EXPECT_TRUE(g_header.wait_parked());
	auto a = submit_as_worker(log, 0);
	auto b = submit_as_worker(log, 1);
	EXPECT_NE(a, b);
	g_replay.arm();
	g_header.release();
	EXPECT_TRUE(g_replay.wait_parked());

	/* The first header has passed verification. A fresh commit also
	 * makes the optional journal probe read the next header. */
	EXPECT_TRUE(remote_write(g_next_blk + 1));
	pfs_test_corrupt_next_leader = true;
	g_replay.release();
	EXPECT_EQ(pfs_log_wait_poll(first), 0);
	EXPECT_EQ(pfs_log_wait_poll(a), PFS_LEADER_ECHECKSUM);
	EXPECT_EQ(pfs_log_wait_poll(b), PFS_LEADER_ECHECKSUM);
	EXPECT_FALSE(pfs_test_corrupt_next_leader.exchange(false));
	EXPECT_EQ(local_read(g_next_blk), 'w');
	EXPECT_EQ(local_read(g_next_blk + 1), 'w');
	pfs_put_mount(mnt);
}

static bool
wait_for_suspend_request(pfs_log_t *log)
{
	auto end = std::chrono::steady_clock::now() + WAIT;
	while (std::chrono::steady_clock::now() < end) {
		mutex_lock(&log->log_mtx);
		auto last = TAILQ_LAST(&log->log_reqhead, req_qhead);
		bool queued = last && last->r_type == LOG_SUSPEND;
		mutex_unlock(&log->log_mtx);
		if (queued)
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	return false;
}

TEST_F(ReplicaRead, PendingSuspendStopsPollOverlap)
{
	ASSERT_TRUE(remote_write(g_next_blk));
	auto mnt = pfs_get_mount(g_pbd);
	ASSERT_NE(mnt, nullptr);
	auto log = &mnt->mnt_log;
	auto reads = pfs_test_leader_reads.load();
	auto replies = pfs_test_poll_replies.load();

	/* POLL and SUSPEND arrive together while the first poll runs.
	 * Leave both queued for the next dispatch. */
	g_header.arm();
	auto first = pfs_log_submit_poll(log);
	EXPECT_TRUE(g_header.wait_parked());
	auto second = pfs_log_submit_poll(log);
	auto suspend = std::async(std::launch::async, pfs_log_suspend, log);
	EXPECT_TRUE(wait_for_suspend_request(log));
	g_replay.arm();
	g_header.release();
	EXPECT_TRUE(g_replay.wait_parked());
	EXPECT_EQ(pfs_test_leader_reads.load() - reads, 1U);

	/* The second poll now needs replay too. SUSPEND is already in
	 * its dispatch, so a third poll must wait for RESUME. */
	EXPECT_TRUE(remote_write(g_next_blk + 1));
	g_header.arm();
	g_replay.release();
	EXPECT_TRUE(g_header.wait_parked());
	auto third = pfs_log_submit_poll(log);
	g_header.release();
	suspend.get();
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 2U);
	EXPECT_EQ(pfs_test_leader_reads.load() - reads, 2U);
	pfs_log_resume(log);
	EXPECT_EQ(pfs_log_wait_poll(first), 0);
	EXPECT_EQ(pfs_log_wait_poll(second), 0);
	EXPECT_EQ(pfs_log_wait_poll(third), 0);
	pfs_put_mount(mnt);
}

TEST_F(ReplicaRead, ChangeWakeupConcurrencyWithPendingPolls)
{
	auto mnt = pfs_get_mount(g_pbd);
	ASSERT_NE(mnt, nullptr);
	auto log = &mnt->mnt_log;
	/* Keep the next batches open while changing the setting. Use worker
	 * IDs that exceed the maximum group count as well. */
	g_header.arm();
	auto hole = std::async(std::launch::async, local_read, g_next_blk);
	EXPECT_TRUE(g_header.wait_parked());
	auto join = [log](unsigned worker) { return submit_as_worker(log, worker); };
	auto first = join(0);
	auto split = join(4);
	EXPECT_NE(first, nullptr);
	EXPECT_NE(first, split);
	EXPECT_EQ(pfs_option_set("wakeup_concurrency", 4), 0);
	auto shared = join(4);
	EXPECT_EQ(first, shared);
	EXPECT_EQ(pfs_option_set("wakeup_concurrency", 256), 0);
	auto last = join(511);
	EXPECT_NE(pfs_option_set("wakeup_concurrency", 257), 0);
	EXPECT_NE(pfs_option_set("wakeup_concurrency", -1), 0);
	EXPECT_NE(pfs_option_set("wakeup_concurrency", 0), 0);
	auto unchanged = join(255);
	EXPECT_EQ(last, unchanged);
	EXPECT_NE(first, last);
	EXPECT_EQ(pfs_option_set("wakeup_concurrency", 1), 0);
	auto merged = join(3);
	EXPECT_EQ(first, merged);
	EXPECT_EQ(pfs_option_set("wakeup_concurrency", 8), 0);
	auto restored = join(4);
	EXPECT_EQ(split, restored);
	g_header.release();
	EXPECT_EQ(hole.get(), 0);
	for (auto &batch : {first, split, shared, last, unchanged, merged, restored}) {
		EXPECT_NE(batch, nullptr);
		if (batch) {
			EXPECT_EQ(pfs_log_wait_poll(batch), 0);
		}
	}
	pfs_put_mount(mnt);
}

TEST_F(ReplicaRead, FirstReadyReaderLeads)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk));
	ASSERT_EQ(local_read(blk), 'a' + blk % 26);

	/* A hole uses synchronous POLL. Park that poll so both mapped
	 * reads join the same pending group before the next check. */
	auto replies = pfs_test_poll_replies.load();
	auto joins = g_joins.load();
	g_header.arm();
	auto hole = std::async(std::launch::async, local_read, blk + 1);
	EXPECT_TRUE(g_header.wait_parked());
	g_submitted.arm();
	auto slow = std::async(std::launch::async, [blk] {
		pfs_log_set_poll_worker(7);
		std::vector<char> scan(128 << 10);
		return pfs_pread(g_fd, scan.data(), scan.size(), blk * BLK);
	});
	EXPECT_TRUE(g_submitted.wait_parked());
	auto fast = std::async(std::launch::async, [blk] {
		pfs_log_set_poll_worker(7);
		return local_read(blk);
	});
	EXPECT_TRUE(wait_for_count(g_joins, joins + 2));
	g_header.release();
	EXPECT_EQ(fast.wait_for(PROBE), std::future_status::ready);
	g_submitted.release();
	EXPECT_EQ(hole.get(), 0);
	EXPECT_EQ(slow.get(), 128 << 10);
	EXPECT_EQ(fast.get(), 'a' + blk % 26);
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 2U);
}

TEST_F(ReplicaRead, ReplayDoesNotWaitForSoloScan)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(FILL_BLOCK + blk));
	ASSERT_EQ(local_read(blk), 'a' + blk % 26);
	ASSERT_TRUE(remote_write(TRUNCATE));

	/* This scan is the only member of the poll that sees the truncate.
	 * Hold it between submission and reaping its data completions. */
	auto replies = pfs_test_poll_replies.load();
	g_submitted.arm();
	std::vector<char> buf(MAX_OVERLAP, 'x');
	auto scan = std::async(std::launch::async, [&] {
		return pfs_pread(g_fd, buf.data(), buf.size(), blk * BLK);
	});
	EXPECT_TRUE(g_submitted.wait_parked());
	EXPECT_TRUE(wait_for_count(pfs_test_poll_replies, replies + 1));
	auto size = std::async(std::launch::async, []() -> off_t {
		struct stat st;
		return pfs_fstat(g_fd, &st) == 0 ? st.st_size : -1;
	});
	EXPECT_EQ(size.wait_for(PROBE), std::future_status::ready);
	g_submitted.release();
	EXPECT_EQ(size.get(), 0);
	EXPECT_EQ(scan.get(), 0);
	EXPECT_EQ(buf, std::vector<char>(MAX_OVERLAP, 'x'));
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, MetadataAndReadsSharePoll)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');
	int fd = pfs_open(g_path.c_str(), O_RDONLY, 0);
	ASSERT_GE(fd, 0);
	auto replies = pfs_test_poll_replies.load();
	auto joins = g_joins.load();
	g_header.arm();
	auto old = std::async(std::launch::async, local_read, blk + 1);
	EXPECT_TRUE(g_header.wait_parked());
	auto syncs = pfs_test_sync_joins.load();
	EXPECT_TRUE(remote_write(TRUNCATE));

	/* All four calls must join the next group, after the old sample. */
	auto seek = std::async(std::launch::async, [fd] {
		pfs_log_set_poll_worker(0);
		return pfs_lseek(fd, 0, SEEK_END);
	});
	auto size = std::async(std::launch::async, []() -> off_t {
		pfs_log_set_poll_worker(0);
		struct stat st;
		return pfs_fstat(g_fd, &st) == 0 ? st.st_size : -1;
	});
	auto read = [blk](size_t len) {
		pfs_log_set_poll_worker(0);
		std::vector<char> buf(len);
		return pfs_pread(g_fd, buf.data(), len, blk * BLK);
	};
	auto unaligned = std::async(std::launch::async, read, 1);
	auto page = std::async(std::launch::async, read, IOSZ);
	EXPECT_TRUE(wait_for_count(pfs_test_sync_joins, syncs + 3));
	EXPECT_TRUE(wait_for_count(g_joins, joins + 1));
	g_header.release();
	old.get();
	EXPECT_EQ(seek.get(), 0);
	EXPECT_EQ(size.get(), 0);
	EXPECT_EQ(unaligned.get(), 0);
	EXPECT_EQ(page.get(), 0);
	EXPECT_EQ(pfs_test_poll_replies.load() - replies, 2U);
	EXPECT_EQ(pfs_close(fd), 0);
	ASSERT_TRUE(remote_write(EXTEND));
}

TEST_F(ReplicaRead, PollCompletesBeforeReaderWaits)
{
	const int blk = g_next_blk;
	ASSERT_TRUE(remote_write(blk));
	ASSERT_EQ(local_read(blk), 'w');
	auto replies = pfs_test_poll_replies.load();
	g_submitted.arm();
	auto reader = std::async(std::launch::async, local_read, blk);
	EXPECT_TRUE(g_submitted.wait_parked());
	EXPECT_TRUE(wait_for_count(pfs_test_poll_replies, replies + 1));
	g_submitted.release();
	EXPECT_EQ(reader.get(), 'w');
}

int
main(int argc, char **argv)
{
	int req[2], rsp[2], rv, st;
	pid_t pid;

	::testing::InitGoogleTest(&argc, argv);
	if (argc != 3) {
		fprintf(stderr, "usage: %s <cluster> <pbdname> "
		    "[gtest flags]\n", argv[0]);
		return 2;
	}
	g_cluster = argv[1];
	g_pbd = argv[2];
	g_path = std::string("/") + g_pbd + "/replica_read";
	if (pipe(req) < 0 || pipe(rsp) < 0)
		return 2;
	pid = fork();
	if (pid < 0)
		return 2;
	if (pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		close(req[1]);
		close(rsp[0]);
		_exit(writer_main(g_cluster, g_pbd, req[0], rsp[1]));
	}
	close(req[0]);
	close(rsp[1]);
	g_req = req[1];
	g_rsp = rsp[0];
	if (read(g_rsp, &rv, sizeof(rv)) != sizeof(rv) || rv != 0) {
		fprintf(stderr, "the writer failed to start\n");
		return 2;
	}

	if (atoi(getenv("TEST_DAEMON_READS") ?: "0"))
		g_mount_flags |= MNTFLG_PFSD;
	if (pfs_mount(g_cluster, g_pbd, 2, g_mount_flags) != 0 ||
	    (g_fd = pfs_open(g_path.c_str(), O_RDONLY, 0)) < 0) {
		fprintf(stderr, "read-only mount failed: %s\n",
		    strerror(errno));
		return 2;
	}
	pfs_log_test_poll_submitted_hook = [] {
		++g_joins;
		g_submitted.hook();
	};
	pfs_mount_test_replay_hook = [] { g_replay.hook(); };
	pfs_log_test_header_read_hook = [] { g_header.hook(); };
	rv = RUN_ALL_TESTS();
	pfs_close(g_fd);
	pfs_umount(g_pbd);
	close(g_req);
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) ||
	    WEXITSTATUS(st) != 0) {
		fprintf(stderr, "the writer failed\n");
		rv = 1;
	}
	return rv;
}
