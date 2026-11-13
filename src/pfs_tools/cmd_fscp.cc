/*
 * Copyright (c) 2017-2021, Alibaba Group Holding Limited
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <sys/stat.h>
#include <sys/param.h>

#include <assert.h>
#include <atomic>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cmd_impl.h"
#include "pfs_api.h"
#include "pfs_devio.h"
#include "pfs_dir.h"
#include "pfs_impl.h"
#include "pfs_mount.h"
#include "pfs_paxos.h"
#include "pfs_trace.h"
#include "pfs_util.h"

/*
 * In PFS, metainfo are stored in two positions, superblocks and log file.
 * The former has stale metainfo, the last has incremental metainfo. PFS should
 * combine both metainfo in superblocks and log file to get correct metainfo.
 *
 * As mentioned above, fscp copies a file system as follows:
 * 	(1) Get used blocks in src PBD
 * 	    mount src PBD with READONLY and get all used blocks.
 * 	(2) Copy used blocks to dst PBD by I/O workers
 * 	    multiple I/O workers are started and each one transfers used blocks
 * 	    of one chunk at one time. The number of workers shouldn't be bigger
 * 	    than valid chunks in PBD.
 * 	(3) Modify leader record of .pfs-paxos in dst PBD
 * 	    checksum should be set to dst pbdname, otherwise disk
 * 	    paxos would fail when verify_leader()
 */

typedef struct opts_fscp {
	opts_common_t   	common;
	int			nworker;
	int			nfrag;	/* pending frag number when copying a block */
	const char		*src_cluster;
	const char		*dst_cluster;
	bool verify;
} opts_fscp_t;

enum {
	TASK_INVALID	= 0,
	TASK_NORMAL	= 1,
	TASK_POSION	= 2,
};

typedef struct fscp_info fscp_info_t;
typedef struct iotask {
	TAILQ_ENTRY(iotask)	t_next;
	int			t_type;
	int			t_ckid;
	oidvect_t		*t_ov;
} iotask_t;
TAILQ_HEAD(task_qhead, iotask);

#define NFRAG_MIN	8	/* min pending fragment number */
#define NFRAG_MAX	(PFS_BLOCK_SIZE / PFS_FRAG_SIZE) /* max pending
							    fragment number */
#define NWORKER_MIN	2	/* min worker number*/
#define NWORKER_MAX	36	/* max worker number */
#define VERIFY_MISMATCH_LIMIT	100	/* stop reporting after this many */
typedef struct fscp_info {
	uint64_t		i_disksize;
	uint64_t		i_chunksize;

	const char		*i_src_cluster;
	const char		*i_src_pbd;
	const char		*i_dst_cluster;
	const char		*i_dst_pbd;
	int  			i_src_iochd;
	int  			i_dst_iochd;
	int			i_dst_local_fd;		/* local paxos lock */

	pthread_mutex_t		i_task_mtx;
	pthread_cond_t		i_task_cond;
	struct task_qhead	i_task_queue;

	int			i_nfrag;		/* pending fragment number */
	std::atomic<int64_t>	i_nblkcopy{0};
	std::atomic<int64_t>	i_nckcopy{0};
	std::atomic<int64_t>	i_nmismatch{0};	/* blocks failed verify (-c) */
	std::atomic<int>	i_ioerr{0};	/* first worker I/O error (<0) */

	int			i_nworker;
	pthread_t		i_workers[NWORKER_MAX];
	bool i_verify;
} fscp_info_t;

static struct option long_opts_fscp[] = {
	{ "help",		optional_argument,	NULL,	'h' },
	{ "nworker",		optional_argument,	NULL,	'w' },
	{ "nfrag",		optional_argument,	NULL,	'n' },
	{ "verify",		no_argument,		NULL,	'c' },
	{ "crc_check",		no_argument,		NULL,	'c' }, /* deprecated alias */
	{ "src_cluster",	optional_argument,	NULL,	'S' },
	{ "dst_cluster",	optional_argument,	NULL,	'D' },
	{ 0 },
};

void
usage_fscp()
{
	printf("pfs fscp [-w ioworkernum] [-n nfragment] [-c|--verify] [-S|--src_cluster=src_cluster] [-D|--dst_cluster=dst_cluster]"
	" src_pbdname dst_pbdname\n"
	"  -h, --help:             show this help message\n"
	"  -w, --nworker:          I/O worker number @ [%d, %d]\n"
	"  -n, --nfrag:            pending fragments number when copying a block @ [%d, %d]\n"
	"  -S, --src_cluster:      source cluster name\n"
	"  -D, --dst_cluster:      destination cluster name\n"
	"  -c, --verify:           after copying each chunk, read it back and "
				"compare source and destination byte for byte; "
				"fscp fails if any block differs. Slower. "
				"(--crc_check is accepted as an alias.)\n\n"
	"copy the whole file system from src to dst, one I/O worker transfers one chunk.\n",
	 NWORKER_MIN, NWORKER_MAX, NFRAG_MIN, NFRAG_MAX);
}

int
getopt_fscp(int argc, char *argv[], cmd_opts_t *co)
{
	int opt;
	opts_fscp_t *co_fscp = (opts_fscp_t*)co;

	co_fscp->nworker = NWORKER_MIN;
	co_fscp->nfrag = NFRAG_MIN;
	co_fscp->src_cluster = CL_DEFAULT;
	co_fscp->dst_cluster = CL_DEFAULT;
	co_fscp->verify = false;
	optind = 1;
	while ((opt = getopt_long(argc, argv, "hw:n:cS:D:", long_opts_fscp, NULL)) != -1) {
		switch (opt) {
		case 'w':
			co_fscp->nworker = atoi(optarg);
			if (co_fscp->nworker > NWORKER_MAX)
				co_fscp->nworker = NWORKER_MAX;
			if (co_fscp->nworker < NWORKER_MIN)
				co_fscp->nworker = NWORKER_MIN;
			break;

		case 'n':
			co_fscp->nfrag = atoi(optarg);
			if (co_fscp->nfrag > (int)NFRAG_MAX)
				co_fscp->nfrag = NFRAG_MAX;
			if (co_fscp->nfrag < NFRAG_MIN)
				co_fscp->nfrag = NFRAG_MIN;
			break;

		case 'S':
			co_fscp->src_cluster = optarg;
			break;

		case 'D':
			co_fscp->dst_cluster = optarg;
			break;

		case 'c':
			co_fscp->verify = true;
			break;

		case 'h':
		default:
			return -1;
		}
	}
	return optind;
}

static bool
skip_block_hole(pfs_bda_t iobda, int holeoff)
{
	int32_t blkoff = iobda % PFS_BLOCK_SIZE;
	if (blkoff >= holeoff)
		return true;

	return false;
}

static int
frag_read(int iochd, pfs_bda_t fragbda, void *buf, int nfrag, int holeoff)
{
	int err, waiterr;
	char *data;
	pfs_bda_t iobda;

	err = waiterr = 0;
	data = (char *)buf;
	iobda = fragbda;
	bool waitio = false;
	for (; nfrag > 0; nfrag--) {
		if (skip_block_hole(iobda, holeoff)) {
			break;
		}

		err = pfsdev_pread_flags(iochd, data, PFS_FRAG_SIZE, iobda,
		    IO_NOWAIT);
		waitio = true;
		if (err < 0) {
			pfs_etrace("read from %d @ %ld, %d failed, err=%d\n",
			    iochd, iobda, PFS_FRAG_SIZE, err);
			break;
		}
		data += PFS_FRAG_SIZE;
		iobda += PFS_FRAG_SIZE;
	}

	if (waitio) {
		waiterr = pfsdev_wait_io(iochd);
		if (err < 0 || waiterr < 0)
			return -EIO;
	}
	return 0;
}

static int
frag_write(int iochd, pfs_bda_t fragbda, void *buf, int nfrag, int32_t holeoff)
{
	int err, waiterr;
	char *data;
	pfs_bda_t iobda;

	err = waiterr = 0;
	data = (char *)buf;
	iobda = fragbda;
	bool waitio = false;
	for (; nfrag > 0; nfrag--) {
		if (skip_block_hole(iobda, holeoff)) {
			break;
		}

		err = pfsdev_pwrite_flags(iochd, data, PFS_FRAG_SIZE, iobda,
		    IO_NOWAIT);
		waitio = true;
		if (err < 0) {
			pfs_etrace("write to %d @ %ld, %d failed, err=%d\n",
			    iochd, iobda, PFS_FRAG_SIZE, err);
			break;
		}
		data += PFS_FRAG_SIZE;
		iobda += PFS_FRAG_SIZE;
	}

	if (waitio) {
		waiterr = pfsdev_wait_io(iochd);
		if (err < 0 || waiterr < 0)
			return -EIO;
	}
	return 0;
}

static int
frag_copy(fscp_info_t *cpinfo, pfs_bda_t fragbda, void *buf, int nfrag, int32_t holeoff)
{
	int err;

	err = frag_read(cpinfo->i_src_iochd, fragbda, buf, nfrag, holeoff);
	if (err < 0)
		return err;

	err = frag_write(cpinfo->i_dst_iochd, fragbda, buf, nfrag, holeoff);
	if (err < 0)
		return err;

	return 0;
}

static int
block_copy(fscp_info_t *cpinfo, pfs_blkno_t blkno, void *iobuf, size_t buflen, int32_t holeoff)
{
	int i, err, nfrag, fragperblk;
	pfs_bda_t fragbda;

	fragbda = blkno * PFS_BLOCK_SIZE;
	fragperblk = PFS_BLOCK_SIZE / PFS_FRAG_SIZE;
	for (i = 0; i < fragperblk; i += nfrag) {
		nfrag = MIN(fragperblk - i, cpinfo->i_nfrag);
		PFS_ASSERT((size_t)nfrag * PFS_FRAG_SIZE <= buflen);

		err = frag_copy(cpinfo, fragbda, iobuf, nfrag, holeoff);
		if (err < 0)
			return err;
		fragbda += (int64_t)nfrag * PFS_FRAG_SIZE;
	}

	cpinfo->i_nblkcopy.fetch_add(1);
	printf("%lu blocks have been copied, %ld chunks are done\r",
	    cpinfo->i_nblkcopy.load(), cpinfo->i_nckcopy.load());
	fflush(stdout);
	return 0;
}

static int
chunk_copy(fscp_info_t *cpinfo, int ckid, oidvect_t *pov)
{
	int i, err;
	int64_t oid;
	pfs_blkno_t blkno;
	void *iobuf;
	int32_t holeoff;

	/*
	 * The devio layer opens devices O_DIRECT and bounces every I/O
	 * whose buffer isn't sector-aligned through a per-I/O
	 * memalign'ed diobuf plus an extra memcpy. malloc() only
	 * guarantees 16-byte alignment (its chunk header misaligns even
	 * mmap'd blocks), so align the iobuf ourselves and let every
	 * frag be submitted directly.
	 */
	err = pfs_mem_memalign(&iobuf, PBD_SECTOR_SIZE,
	    PFS_FRAG_SIZE * cpinfo->i_nfrag, M_IO_TMPBUF);
	PFS_ASSERT(err == 0);

	for (i = oidvect_begin(pov); i < oidvect_end(pov); i++) {
		oid = oidvect_get(pov, i);
		holeoff = oidvect_get_holeoff(pov, i);
		blkno = (int64_t)ckid * PFS_NBT_PERCHUNK + oid;
		err = block_copy(cpinfo, blkno, iobuf,
		    cpinfo->i_nfrag * PFS_FRAG_SIZE, holeoff);
		if (err < 0) {
			pfs_etrace("copy %lld blk in chunk %d failed, err=%d\n",
			    blkno, ckid, err);
			pfs_mem_free(iobuf, M_IO_TMPBUF);
			return err;
		}
	}
	pfs_mem_free(iobuf, M_IO_TMPBUF);

	cpinfo->i_nckcopy.fetch_add(1);
	printf("%lu blocks have been copied, %ld chunks are done\r",
	    cpinfo->i_nblkcopy.load(), cpinfo->i_nckcopy.load());
	fflush(stdout);

	/*
	 * If copying a large PBD, we can track progress by log file.
	 */
	pfs_itrace("%lu blocks have been copied, %ld chunks are done\n",
	    cpinfo->i_nblkcopy.load(), cpinfo->i_nckcopy.load());
	return 0;
}

static int
chunk_verify(fscp_info_t *cpinfo, int ckid, oidvect_t *pov)
{
	int64_t oid;
	pfs_blkno_t blkno;
	void *src_iobuf;
	void *dst_iobuf;
	int32_t holeoff;
	int32_t i, j, err, nfrag, fragperblk, nmismatch;
	pfs_bda_t fragbda;

	/*
	 * The mismatch count has already hit the limit: there is nothing
	 * useful left to report, so skip the read-back entirely rather
	 * than emitting one more "chunk N verify: 1 block(s) mismatch"
	 * line per remaining chunk.
	 */
	if (cpinfo->i_nmismatch.load() >= VERIFY_MISMATCH_LIMIT)
		return 0;

	/* sector-aligned for O_DIRECT, see chunk_copy() */
	err = pfs_mem_memalign(&src_iobuf, PBD_SECTOR_SIZE, PFS_BLOCK_SIZE, M_IO_TMPBUF);
	PFS_ASSERT(err == 0);
	err = pfs_mem_memalign(&dst_iobuf, PBD_SECTOR_SIZE, PFS_BLOCK_SIZE, M_IO_TMPBUF);
	PFS_ASSERT(err == 0);

	err = 0;
	nmismatch = 0;
	fragperblk = PFS_BLOCK_SIZE / PFS_FRAG_SIZE;
	for (i = oidvect_begin(pov); i < oidvect_end(pov); i++) {
		oid = oidvect_get(pov, i);
		holeoff = oidvect_get_holeoff(pov, i);
		blkno = (int64_t)ckid * PFS_NBT_PERCHUNK + oid;
		fragbda = blkno * PFS_BLOCK_SIZE;

		for (j = 0; j < fragperblk; j += nfrag) {
			nfrag = MIN(fragperblk - j, cpinfo->i_nfrag);

			err = frag_read(cpinfo->i_src_iochd, fragbda,
			    (char *)src_iobuf + j * PFS_FRAG_SIZE,
			    nfrag, holeoff);
			if (err < 0)
				goto out;
			err = frag_read(cpinfo->i_dst_iochd, fragbda,
			    (char *)dst_iobuf + j * PFS_FRAG_SIZE,
			    nfrag, holeoff);
			if (err < 0)
				goto out;

			fragbda += (int64_t)nfrag * PFS_FRAG_SIZE;
		}

		if (holeoff > 0) {
			int cmp_len = (uint32_t)holeoff > PFS_BLOCK_SIZE ?
			    PFS_BLOCK_SIZE : holeoff;

			/*
			 * Compare the source and destination blocks byte for
			 * byte and report the offset of the first differing
			 * byte on a mismatch. Count the mismatch and keep
			 * going so one bad block doesn't hide the others.
			 */
			if (memcmp(src_iobuf, dst_iobuf, cmp_len) != 0) {
				int off = 0;

				while (off < cmp_len &&
				    ((char *)src_iobuf)[off] ==
				    ((char *)dst_iobuf)[off])
					off++;

				pfs_etrace("block mismatch! ckid=%d, oid=%ld, "
				    "blkno=%ld, holeoff=%d, first_diff=%d\n",
				    ckid, oid, blkno, holeoff, off);

				/*
				 * Report the mismatch on the terminal as well.
				 * pfs_trace_redirect() has moved stderr into the
				 * destination log file by the time the workers
				 * run, so the log line alone leaves the user in
				 * the dark about a bad copy. The
				 * VERIFY_MISMATCH_LIMIT cap keeps the terminal
				 * from flooding, and the leading newline ends
				 * the chunk_copy progress line, which is
				 * printed with a carriage return and would
				 * otherwise overwrite this message.
				 */
				printf("\nblock mismatch! ckid=%d, oid=%ld, "
				    "blkno=%ld, holeoff=%d, first_diff=%d\n",
				    ckid, oid, blkno, holeoff, off);
				fflush(stdout);

				nmismatch++;
				cpinfo->i_nmismatch.fetch_add(1);

				/*
				 * Stop reporting after the limit: a systematically
				 * corrupt source or destination would otherwise
				 * spam the log with one line per bad block. The
				 * accumulated count still tells the user how many
				 * blocks were affected, and the final message in
				 * fscp() distinguishes this case.
				 */
				if (cpinfo->i_nmismatch.load() >= VERIFY_MISMATCH_LIMIT) {
					err = 0;
					goto out;
				}
			}
		}
	}

	if (nmismatch > 0) {
		pfs_itrace("chunk %d verify: %d block(s) mismatch\n",
		    ckid, nmismatch);
		printf("chunk %d verify: %d block(s) mismatch\n",
		    ckid, nmismatch);
		fflush(stdout);
	} else
		pfs_itrace("chunk %d verified\n", ckid);

out:
	pfs_mem_free(src_iobuf, M_IO_TMPBUF);
	src_iobuf = NULL;
	pfs_mem_free(dst_iobuf, M_IO_TMPBUF);
	dst_iobuf = NULL;
	return err;
}

static void
iotask_enqueue(fscp_info_t *cpinfo, iotask_t *task)
{
	mutex_lock(&cpinfo->i_task_mtx);
	TAILQ_INSERT_TAIL(&cpinfo->i_task_queue, task, t_next);
	cond_signal(&cpinfo->i_task_cond);
	mutex_unlock(&cpinfo->i_task_mtx);
}

static iotask_t*
iotask_dequeue(fscp_info_t *cpinfo)
{
	iotask_t *task = NULL;

	mutex_lock(&cpinfo->i_task_mtx);
	while (TAILQ_EMPTY(&cpinfo->i_task_queue))
		cond_wait(&cpinfo->i_task_cond, &cpinfo->i_task_mtx);
	task = TAILQ_FIRST(&cpinfo->i_task_queue);
	TAILQ_REMOVE(&cpinfo->i_task_queue, task, t_next);
	mutex_unlock(&cpinfo->i_task_mtx);

	return task;
}

/*
 * Record the first worker I/O error. A later error must not overwrite it,
 * so the first one wins: compare_exchange_strong() only stores the new
 * error if the counter still holds the expected value of 0.
 */
static void
set_first_ioerr(std::atomic<int> *ioerr, int err)
{
	int expected = 0;

	ioerr->compare_exchange_strong(expected, err);
}

static void *
ioworker_main(void *arg)
{
	int err;
	iotask_t *task;
	fscp_info_t *cpinfo = (fscp_info_t *)arg;

	for (;;) {
		task = iotask_dequeue(cpinfo);
		if (task->t_type == TASK_POSION) {
			free(task);
			break;
		}

		PFS_ASSERT(task->t_type == TASK_NORMAL);
		PFS_ASSERT(task->t_ckid >= 0);
		PFS_ASSERT(task->t_ov != NULL);

		/*
		 * Once any worker hits an I/O error the device is broken, so
		 * stop copying. Drain the remaining queued tasks instead, so
		 * every worker reaches its poison sentinel and the queue is
		 * left empty for fscpinfo_fini(). A genuinely fatal error is
		 * reported once; the main thread prints it and cleans up.
		 */
		if (cpinfo->i_ioerr.load() == 0) {
			err = chunk_copy(cpinfo, task->t_ckid, task->t_ov);
			if (err < 0) {
				pfs_etrace("copy chunk %d failed, err=%d\n",
				    task->t_ckid, err);
				set_first_ioerr(&cpinfo->i_ioerr, err);
			} else if (cpinfo->i_verify) {
				err = chunk_verify(cpinfo, task->t_ckid, task->t_ov);
				if (err < 0) {
					pfs_etrace("verify chunk %d failed, err=%d\n",
					    task->t_ckid, err);
					set_first_ioerr(&cpinfo->i_ioerr, err);
				}
			}
		}

		oidvect_fini(task->t_ov);
		task->t_ov = NULL;
		free(task);
	}

	return NULL;
}

static void
start_all_workers(fscp_info_t *cpinfo)
{
	int i, err;

	for (i = 0; i < cpinfo->i_nworker; i++) {
		err = pthread_create(&cpinfo->i_workers[i], NULL, ioworker_main,
		    cpinfo);
		PFS_ASSERT(err == 0);
	}

	printf("start %u I/O workers\n", cpinfo->i_nworker);
	fflush(stdout);
}

static void
stop_all_workers(fscp_info_t *cpinfo)
{
	int i, err;
	iotask_t* posion_task;

	if (cpinfo->i_nworker == 0)
		return;

	/* send posion to worker threads */
	for (i = 0; i < cpinfo->i_nworker; ++i) {
		if (cpinfo->i_workers[i] == 0)
			continue;
		posion_task = (iotask_t*)malloc(sizeof(*posion_task));
		if (posion_task == NULL)
			exit(ENOMEM);

		memset(posion_task, 0, sizeof(*posion_task));
		posion_task->t_type = TASK_POSION;
		posion_task->t_ckid = -1;
		iotask_enqueue(cpinfo, posion_task);
	}

	for (i = 0; i < cpinfo->i_nworker; ++i) {
		if (cpinfo->i_workers[i] == 0)
			continue;
		err = pthread_join(cpinfo->i_workers[i], NULL);
		PFS_ASSERT(err == 0);
		cpinfo->i_workers[i] = 0;
	}

	printf("\nstop %d I/O workers\n", cpinfo->i_nworker);
	cpinfo->i_nworker = 0;
}

static void
fscpinfo_init(fscp_info_t *cpinfo, const char *src, const char *dst,
    opts_fscp_t *co_fscp)
{
	int i;

	/*
	 * Do not memset() the whole structure: it holds std::atomic
	 * members, which are not trivially copyable and must not be
	 * overwritten by a byte-wise clear. Initialize every member
	 * explicitly instead.
	 */
	cpinfo->i_disksize = 0;
	cpinfo->i_chunksize = 0;
	cpinfo->i_src_cluster = co_fscp->src_cluster;
	cpinfo->i_src_pbd = src;
	cpinfo->i_dst_cluster = co_fscp->dst_cluster;
	cpinfo->i_dst_pbd = dst;
	cpinfo->i_src_iochd = -1;
	cpinfo->i_dst_iochd = -1;
	cpinfo->i_dst_local_fd = -1;
	cpinfo->i_nblkcopy = 0;
	cpinfo->i_nckcopy = 0;
	cpinfo->i_nmismatch = 0;
	cpinfo->i_ioerr = 0;
	cpinfo->i_nfrag = co_fscp->nfrag;
	cpinfo->i_verify = co_fscp->verify;

	mutex_init(&cpinfo->i_task_mtx);
	cond_init(&cpinfo->i_task_cond, NULL);
	TAILQ_INIT(&cpinfo->i_task_queue);

	cpinfo->i_nworker = co_fscp->nworker;
	for (i = 0; i < NWORKER_MAX; i++)
		cpinfo->i_workers[i] = 0;
}

static void
fscpinfo_fini(fscp_info_t *cpinfo)
{
	mutex_destroy(&cpinfo->i_task_mtx);
	cond_destroy(&cpinfo->i_task_cond);
	PFS_ASSERT(TAILQ_EMPTY(&cpinfo->i_task_queue) == true);

	if (cpinfo->i_dst_local_fd >= 0) {
		close(cpinfo->i_dst_local_fd);
		cpinfo->i_dst_local_fd = -1;
	}

	if (cpinfo->i_dst_iochd >= 0) {
		(void)pfsdev_close(cpinfo->i_dst_iochd);
		cpinfo->i_dst_iochd = -1;
	}
	cpinfo->i_dst_cluster = NULL;
	cpinfo->i_dst_pbd = NULL;

	if (cpinfo->i_src_iochd >= 0) {
		(void)pfsdev_close(cpinfo->i_src_iochd);
		cpinfo->i_src_iochd = -1;
	}
	cpinfo->i_src_cluster = NULL;
	cpinfo->i_src_pbd = NULL;

	cpinfo->i_disksize = 0;
	cpinfo->i_chunksize = 0;
	cpinfo->i_nblkcopy = 0;
	cpinfo->i_nckcopy = 0;
	cpinfo->i_nfrag = 0;
}

static int
get_pbdsize(const char *cluster, const char *pbdname, struct pbdinfo *info)
{
	int err, iochd;

	/* open pbd and get disk size from device */
	iochd = pfsdev_open(cluster, pbdname, DEVFLG_RD);
	if (iochd < 0) {
		pfs_etrace("cant open pbd %s, err=%d\n", pbdname, iochd);
		return iochd;
	}

	err = pfsdev_info(iochd, info);
	if (err < 0) {
		pfs_etrace("cant get pbd %s info, err=%d\n", pbdname, err);
		(void)pfsdev_close(iochd);
		return err;
	}
	PFS_ASSERT(info->pi_chunksize == PBD_CHUNK_SIZE);

	(void)pfsdev_close(iochd);
	return 0;
}

static int
check_pbdsize(fscp_info_t *cpinfo)
{
	int err;
	struct pbdinfo src_pi;
	struct pbdinfo dst_pi;

	/* open pbd and get disk size from device */
	err = 0;
	err = get_pbdsize(cpinfo->i_src_cluster, cpinfo->i_src_pbd, &src_pi);
	err |= get_pbdsize(cpinfo->i_dst_cluster, cpinfo->i_dst_pbd, &dst_pi);
	if (err < 0) {
		usage_fscp();
		return err;
	}

	pfs_itrace("src %s disk size=%#llx, chunk size=%#llx\n",
	    cpinfo->i_src_pbd, (unsigned long long)src_pi.pi_disksize,
	    (unsigned long long)src_pi.pi_chunksize);

	pfs_itrace("dst %s disk size=%#llx, chunk size=%#llx\n",
	    cpinfo->i_dst_pbd, (unsigned long long)dst_pi.pi_disksize,
	    (unsigned long long)dst_pi.pi_chunksize);

	if (src_pi.pi_chunksize != dst_pi.pi_chunksize) {
		pfs_etrace("chunk size of src=%#llx and dst=%#llx not equal!\n",
		    (unsigned long long)dst_pi.pi_chunksize,
		    (unsigned long long)src_pi.pi_chunksize);
		return -EINVAL;
	}
	if (src_pi.pi_disksize > dst_pi.pi_disksize) {
		pfs_etrace("src disk can't be bigger than dst disk.\n");
		return -EINVAL;
	} else if (src_pi.pi_disksize < dst_pi.pi_disksize) {
		pfs_itrace("src disk is smaller than dst disk, run 'growfs' on"
		    " dst after 'fscp'\n");
	}

	cpinfo->i_chunksize = src_pi.pi_chunksize;
	cpinfo->i_disksize = src_pi.pi_disksize;
	printf("copy info: disk size %#llx, chunk size %#llx, nchunk %ld\n",
	       (unsigned long long)cpinfo->i_disksize,
	       (unsigned long long)cpinfo->i_chunksize,
	       cpinfo->i_disksize / cpinfo->i_chunksize);

	return 0;
}

static int
list_used_blocks(fscp_info_t *cpinfo, oidvect_t **ov_array, int *nov)
{
	int i, err, nck;
	pfs_mount_t *mnt;
	oidvect_t *pov;

	/* get all used blocks */
	err = pfs_mount(cpinfo->i_src_cluster, cpinfo->i_src_pbd, 0,
	    PFS_TOOL | PFS_RD);
	if (err < 0) {
		pfs_etrace("mount %s failed, err=%d\n", cpinfo->i_src_pbd, err);
		return err;
	}
	mnt = pfs_get_mount(cpinfo->i_src_pbd);
	PFS_ASSERT(mnt != NULL);

	nck = mnt->mnt_nchunk;
	pov = (oidvect_t *)malloc(nck * sizeof(oidvect_t));
	if (pov == NULL)
		exit(ENOMEM);

	memset(pov, 0, nck * sizeof(oidvect_t));
	for (i = 0; i < nck; i++) {
		oidvect_init(&pov[i]);
		err = pfs_list_used(mnt, MT_BLKTAG, i, &pov[i]);
		PFS_ASSERT(err == 0);
	}

	pfs_put_mount(mnt);
	err = pfs_umount(cpinfo->i_src_pbd);
	PFS_ASSERT(err == 0);

	*ov_array = pov;
	*nov = nck;
	return err;
}

static int
fscp(fscp_info_t *cpinfo)
{
	int err, i, nov, stderrfd;
	oidvect_t *ov_array = NULL;
	iotask_t *task;
	int64_t nblk = 0;

	err = check_pbdsize(cpinfo);
	if (err < 0)
		goto out;

	cpinfo->i_dst_local_fd = paxos_hostid_local_lock(cpinfo->i_dst_pbd, 0,
	    __func__);
	if (cpinfo->i_dst_local_fd < 0) {
		err = cpinfo->i_dst_local_fd;
		goto out;
	}

	/*
	 * stderr is closed if list_used_blocks() returns. So duplicate
	 * it firstly.
	 */
	stderrfd = dup(STDERR_FILENO);
	err = list_used_blocks(cpinfo, &ov_array, &nov);
	dup2(stderrfd, STDERR_FILENO);
	if (err < 0)
		goto out;
	printf("[1] get used blocks list in %s(%d chunks) successfully\n",
	    cpinfo->i_src_pbd, nov);

	/* redirect stderr to dst log */
	pfs_trace_redirect(cpinfo->i_dst_pbd, 0);

	cpinfo->i_src_iochd = pfsdev_open(cpinfo->i_src_cluster, cpinfo->i_src_pbd,
	    DEVFLG_RD);
	if (cpinfo->i_src_iochd < 0)
		ERR_GOTO(EIO, out);
	cpinfo->i_dst_iochd = pfsdev_open(cpinfo->i_dst_cluster, cpinfo->i_dst_pbd,
	    DEVFLG_RDWR|DEVFLG_REQ_SAFE);
	if (cpinfo->i_dst_iochd < 0)
		ERR_GOTO(EIO, out);

	/*
	 * One I/O worker copies one chunk, so worker number shouldn't be
	 * bigger than chunk number.
	 */
	cpinfo->i_nworker = MIN(cpinfo->i_nworker, nov);
	start_all_workers(cpinfo);
	for (i = 0; i < nov; i++) {
		nblk += oidvect_end(&ov_array[i]) - oidvect_begin(&ov_array[i]);
		task = (iotask_t *)malloc(sizeof(*task));
		if (task == NULL)
			exit(ENOMEM);
		memset(task, 0, sizeof(*task));

		task->t_type = TASK_NORMAL;
		task->t_ckid = i;
		task->t_ov = &ov_array[i];
		iotask_enqueue(cpinfo, task);
	}
	printf("[2] send %d chunk copy tasks, %ld used blks\n", nov, nblk);

	stop_all_workers(cpinfo);

	/*
	 * A worker I/O error also makes the copy unreliable: fail here,
	 * after all workers have finished and been joined, so the cleanup in
	 * `out:` closes both devices and releases the paxos lock. Report it
	 * on the terminal too, since pfs_trace_redirect() has moved stderr
	 * into the destination log by the time the workers run.
	 */
	if (cpinfo->i_ioerr.load() != 0) {
		int ioerr = cpinfo->i_ioerr.load();

		pfs_etrace("fscp failed: I/O error %d while copying\n",
		    -ioerr);
		printf("fscp failed: I/O error %d while copying\n",
		    -ioerr);
		err = ioerr;
		goto out;
	}

	PFS_ASSERT(cpinfo->i_nblkcopy.load() == nblk);
	free(ov_array);
	ov_array = NULL;

	/*
	 * If -c found any differing block, the copy is not reliable: fail
	 * here, after all workers have finished and been joined, so the
	 * cleanup in `out:` closes the devices and releases the paxos lock.
	 * Do not update the paxos leader record of a bad copy. Report it on
	 * the terminal too, since stderr is now the destination log.
	 */
	if (cpinfo->i_nmismatch.load() > 0) {
		int64_t nmismatch = cpinfo->i_nmismatch.load();

		if (nmismatch >= VERIFY_MISMATCH_LIMIT) {
			pfs_etrace("fscp failed: %ld or more block(s) "
			    "mismatch between source and destination "
			    "(too many errors, stopped counting)\n",
			    nmismatch);
			printf("fscp failed: %ld or more block(s) "
			    "mismatch between source and destination "
			    "(too many errors, stopped counting)\n",
			    nmismatch);
		} else {
			pfs_etrace("fscp failed: %ld block(s) mismatch between "
			    "source and destination\n", nmismatch);
			printf("fscp failed: %ld block(s) mismatch between "
			    "source and destination\n", nmismatch);
		}
		err = -EIO;
		goto out;
	}

	err = paxos_leader_reset(cpinfo->i_dst_iochd, cpinfo->i_dst_pbd);
	if (err < 0) {
		pfs_etrace("modify pfs_leader_record of %s failed, err=%d\n",
		    cpinfo->i_dst_pbd, err);
		goto out;
	}
	printf("[3] update %s paxos leader successfully\n", cpinfo->i_dst_pbd);

out:
	if (cpinfo->i_src_iochd >= 0) {
		(void)pfsdev_close(cpinfo->i_src_iochd);
		cpinfo->i_src_iochd = -1;
	}

	if (cpinfo->i_dst_iochd >= 0) {
		(void)pfsdev_close(cpinfo->i_dst_iochd);
		cpinfo->i_dst_iochd = -1;
	}

	if (ov_array) {
		for (i = 0; i < nov; i++)
			oidvect_fini(&ov_array[i]);
		free(ov_array);
		ov_array = NULL;
	}

	if (cpinfo->i_dst_local_fd >= 0) {
		close(cpinfo->i_dst_local_fd);
		cpinfo->i_dst_local_fd = -1;
	}

	return err;
}

int
cmd_fscp(int argc, char *argv[], cmd_opts_t *co)
{
	int err;
	fscp_info_t cpinfo;
	opts_fscp_t *co_fscp = (opts_fscp_t *)co;

	if (argc < 2) {
		usage_fscp();
		return -1;
	}

	fscpinfo_init(&cpinfo, argv[0], argv[1], co_fscp);
	err = fscp(&cpinfo);
	fscpinfo_fini(&cpinfo);

	if (err == 0) {
		printf("pfs fscp successfully\n");
		return 0;
	} else {
		printf("pfs fscp failed!\n");
		if (err < 0)
			errno = -err;
		return -1;
	}
}

PFSCMD_INFO(fscp, 0, PFS_RDWR, getopt_fscp, cmd_fscp, usage_fscp, "transfer pfs pbd data");
