// SPDX-License-Identifier: Apache-2.0
// Random reads, sequential scans and file size checks through libpfs.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <latch>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "pfs_impl.h"
#include "pfs_api.h"
#include "pfs_log.h"
#include "pfs_option.h"
#include "../ipc/access_spreader.h"

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono;
constexpr size_t MiB = 1 << 20;
constexpr size_t page = 8192;
constexpr uint64_t magic = 0x5046534252414e44ULL;
std::atomic<bool> interrupted{false};
static_assert(std::atomic<bool>::is_always_lock_free);

struct Options {
	std::string pbd, reuse, metadata;
	std::vector<unsigned> clients{1, 2, 4, 8, 16, 32, 64, 96, 128, 256, 512, 704};
	std::vector<unsigned> groups{1, 4, 8, 16, 32, 64};
	std::vector<unsigned> reads_per_seek;
	unsigned size_mib = 1024, warmup = 1, duration = 5, repeats = 1;
	unsigned scan_kib = 0;
	bool keep = false;
};

void usage()
{
	puts("pfs_replica_bench PBD [options]\n"
	    "Use an idle, formatted PolarFS volume. Creates and fills a unique file,\n"
	    "remounts read-only for the sweep, then removes the file.\n"
	    "  --size-mib N               default 1024\n"
	    "  --scan-kib N               sequential reads, 8..4096 KiB in 8 KiB steps\n"
	    "  --metadata MODE            size checks only: lseek, fstat or mixed\n"
	    "  --reads-per-seek LIST      one SEEK_END per N reads, 0 for reads alone\n"
	    "  --clients LIST             default 1,2,4,8,16,32,64,96,128,256,512,704\n"
	    "  --groups LIST              poll groups per mount, default 1,4,8,16,32,64\n"
	    "  --warmup N                 seconds per point, default 1\n"
	    "  --seconds N                measured seconds per point, default 5\n"
	    "  --repeats N                sweeps, default 1\n"
	    "  --keep                     leave the generated file in place\n"
	    "  --reuse /PBD/name          only read a previously generated file");
}

unsigned number(std::string_view s, unsigned lo, unsigned hi)
{
	unsigned n;
	auto end = s.data() + s.size();
	auto r = std::from_chars(s.data(), end, n);
	if (r.ec != std::errc{} || r.ptr != end || n < lo || n > hi)
		throw std::invalid_argument("invalid number '" + std::string(s) + "'");
	return n;
}

std::vector<unsigned> list(std::string_view s, unsigned lo, unsigned hi)
{
	std::vector<unsigned> values;
	for (;;) {
		auto pos = s.find(',');
		values.push_back(number(s.substr(0, pos), lo, hi));
		if (pos == s.npos)
			return values;
		s.remove_prefix(pos + 1);
	}
}

Options parse(int argc, char **argv)
{
	Options o;
	o.pbd = argv[1];
	if (o.pbd.empty() || o.pbd[0] == '-' || o.pbd.find('/') != o.pbd.npos ||
	    o.pbd.size() >= PFS_MAX_PBDLEN || o.pbd == "." || o.pbd == "..")
		throw std::invalid_argument("expected a PBD name without /dev/");
	for (int i = 2; i < argc; ++i) {
		std::string arg = argv[i];
		if (arg == "--keep") {
			o.keep = true;
			continue;
		}
		if (++i == argc)
			throw std::invalid_argument("missing value for " + arg);
		std::string val = argv[i];
		if (val.empty())
			throw std::invalid_argument("empty value for " + arg);
		if (arg == "--clients") o.clients = list(val, 1, 4096);
		else if (arg == "--groups")
			o.groups = list(val, 1, pfsutil::AccessSpreader::kMaxCpus);
		else if (arg == "--size-mib") o.size_mib = number(val, 1, 1U << 26);
		else if (arg == "--reads-per-seek")
			o.reads_per_seek = list(val, 0, 1000000000);
		else if (arg == "--metadata") {
			if (val != "lseek" && val != "fstat" && val != "mixed")
				throw std::invalid_argument("expected lseek, fstat or mixed");
			o.metadata = val;
		}
		else if (arg == "--scan-kib") {
			o.scan_kib = number(val, 8, 4096);
			if (o.scan_kib % 8)
				throw std::invalid_argument("--scan-kib must be a multiple of 8");
		}
		else if (arg == "--seconds") o.duration = number(val, 1, 86400);
		else if (arg == "--warmup") o.warmup = number(val, 0, 86400);
		else if (arg == "--repeats") o.repeats = number(val, 1, 1000);
		else if (arg == "--reuse") o.reuse = val;
		else throw std::invalid_argument("unknown option " + arg);
	}
	if (!o.metadata.empty() && o.scan_kib)
		throw std::invalid_argument("--metadata and --scan-kib are mutually exclusive");
	if (!o.metadata.empty() && !o.reads_per_seek.empty())
		throw std::invalid_argument("--metadata and --reads-per-seek are mutually exclusive");
	if (!o.reuse.empty() && !o.reuse.starts_with("/" + o.pbd + "/"))
		throw std::invalid_argument("--reuse requires a path on the selected PBD");
	return o;
}

int checked(int result, const char *what)
{
	if (result < 0)
		throw std::system_error(errno, std::generic_category(), what);
	return result;
}

void check_stop()
{
	if (interrupted.load(std::memory_order_relaxed))
		throw std::runtime_error("interrupted");
}

// Tool mounts use the reserved tool host ID and leave pfsd's admin socket alone.
struct Mount {
	const Options &o;
	int fd = -1;
	bool mounted = true;

	Mount(const Options &options, int mode) : o(options)
	{
		// PFS_TOOL redirects stderr. Keep benchmark diagnostics on the terminal.
		int saved = checked(dup(STDERR_FILENO), "dup");
		int rv = pfs_mount("disk", o.pbd.c_str(), 0, PFS_TOOL | mode);
		int err = errno;
		int restored = dup2(saved, STDERR_FILENO);
		close(saved);
		if (rv < 0)
			throw std::system_error(err, std::generic_category(), "pfs_mount");
		checked(restored, "restore stderr");
	}
	void finish()
	{
		if (fd >= 0) {
			int rv = pfs_close(fd);
			fd = -1;
			checked(rv, "pfs_close");
		}
		checked(pfs_umount(o.pbd.c_str()), "pfs_umount");
		mounted = false;
	}
	~Mount()
	{
		if (fd >= 0)
			pfs_close(fd);
		if (mounted)
			pfs_umount(o.pbd.c_str());
	}
};

struct Dataset {
	std::string path;
	bool created = false;
	ino_t ino = 0;

	void prepare(const Options &o)
	{
		Mount writer(o, PFS_RDWR);
		fprintf(stderr, "Writing %u MiB to %s\n", o.size_mib, path.c_str());
		writer.fd = checked(pfs_open(path.c_str(), O_CREAT | O_EXCL | O_RDWR,
		    0600), "exclusive create");
		created = true;
		struct stat st;
		checked(pfs_fstat(writer.fd, &st), "pfs_fstat");
		ino = st.st_ino;
		std::vector<uint64_t> data(MiB / sizeof(uint64_t));
		std::mt19937_64 rng(42);
		for (off_t off = 0; off < off_t(o.size_mib) * MiB; off += MiB) {
			check_stop();
			std::generate(data.begin(), data.end(), std::ref(rng));
			for (size_t i = 0; i < MiB; i += page) {
				auto tag = magic ^ (off + i);
				data[i / 8] = tag;
				data[(i + page) / 8 - 1] = ~tag;
			}
			auto n = pfs_pwrite(writer.fd, data.data(), MiB, off);
			if (n != MiB)
				throw std::system_error(n < 0 ? errno : EIO,
				    std::generic_category(), "prepare pfs_pwrite");
		}
		checked(pfs_fsync(writer.fd), "pfs_fsync");
		writer.finish();
	}

	void cleanup(const Options &o)
	{
		if (!created || o.keep)
			return;
		Mount writer(o, PFS_RDWR);
		struct stat st;
		checked(pfs_stat(path.c_str(), &st), "cleanup pfs_stat");
		if (st.st_ino != ino)
			throw std::runtime_error("refusing to remove a replaced file");
		checked(pfs_unlink(path.c_str()), "pfs_unlink");
		writer.finish();
		fprintf(stderr, "Removed %s\n", path.c_str());
	}
};

// One histogram per client and operation. Each power of two above 512 us has 256 bins.
struct alignas(64) Stats {
	std::array<uint64_t, 64 * 256> hist{};
	uint64_t count = 0, ns = 0;

	void record(uint64_t elapsed)
	{
		++count;
		ns += elapsed;
		uint64_t us = elapsed ? (elapsed - 1) / 1000 : 0;
		unsigned shift = us < 512 ? 0 : std::bit_width(us) - 9;
		++hist[shift * 256 + (us >> shift)];
	}
	unsigned long long percentile(unsigned pct) const
	{
		auto remaining = (count * pct + 99) / 100;
		for (size_t i = 0; i < hist.size(); ++i) {
			if (hist[i] >= remaining) {
				unsigned shift = i < 512 ? 0 : i / 256 - 1;
				return (i + 1 - shift * 256) << shift;
			}
			remaining -= hist[i];
		}
		throw std::logic_error("incomplete histogram");
	}
};

Stats combine(const std::vector<Stats> &results)
{
	Stats total;
	for (const auto &s : results) {
		total.count += s.count;
		total.ns += s.ns;
		for (size_t i = 0; i < s.hist.size(); ++i)
			total.hist[i] += s.hist[i];
	}
	return total;
}

void print_latency(const Stats &s)
{
	if (s.count == 0) {
		printf(",,,,");
		return;
	}
	printf(",%.2f,%llu,%llu,%llu", double(s.ns) / s.count / 1000,
	    s.percentile(50), s.percentile(95), s.percentile(99));
}

void point(const Options &o, const std::string &path, int fd, uint64_t bytes, unsigned repeat,
    unsigned clients, unsigned groups, unsigned reads_per_seek)
{
	std::vector<Stats> results(clients);
	std::vector<Stats> seeks(reads_per_seek ? clients : 0);
	std::vector<std::thread> threads;
	std::latch ready(clients), start(1);
	std::atomic<int> error{0};
	Clock::time_point begin, end;
	const bool metadata = !o.metadata.empty();
	const bool mix = !o.reads_per_seek.empty();
	const size_t len = o.scan_kib ? o.scan_kib * 1024 : page;
	const uint64_t requests = bytes / len;
	if (!requests)
		throw std::invalid_argument("scan read exceeds file size");
	auto reader = [&](unsigned id) {
		pfs_log_set_poll_worker(id);
		// lseek locks the descriptor exclusively. Model separate backends.
		int own_fd = -1;
		if (metadata || mix) {
			own_fd = pfs_open(path.c_str(), O_RDONLY, 0);
			if (own_fd < 0)
				error.store(errno);
		}
		int read_fd = mix ? own_fd : fd;
		bool seek = mix || o.metadata == "lseek" || (o.metadata == "mixed" && id % 2 == 0);
		// Stagger size checks without perturbing the random page sequence.
		std::mt19937 phase(42 + id);
		unsigned remaining = std::uniform_int_distribution<unsigned>(0, reads_per_seek)(phase);
		std::unique_ptr<void, decltype(&std::free)> storage(
		    metadata ? nullptr : std::aligned_alloc(PBD_SECTOR_SIZE, len), std::free);
		auto buf = static_cast<uint64_t *>(storage.get());
		if (!metadata && !buf)
			error.store(ENOMEM);
		std::mt19937_64 rng(1 + id);
		std::uniform_int_distribution<uint64_t> choose(0, requests - 1);
		uint64_t next = requests * id / clients;
		ready.count_down();
		start.wait();
		while (!interrupted.load(std::memory_order_relaxed) &&
		    !error.load(std::memory_order_relaxed)) {
			bool seek_due = reads_per_seek && remaining == 0;
			bool check_size = metadata || seek_due;
			uint64_t off = 0;
			if (!check_size) {
				off = (o.scan_kib ? next : choose(rng)) * len;
				if (o.scan_kib && ++next == requests)
					next = 0;
				if (reads_per_seek)
					--remaining;
			}
			auto before = Clock::now();
			if (before >= end)
				break;
			Clock::time_point after;
			if (check_size) {
				struct stat st;
				off_t size = seek ? pfs_lseek(own_fd, 0, SEEK_END) :
				    (pfs_fstat(own_fd, &st) < 0 ? -1 : st.st_size);
				after = Clock::now();
				if (size != (off_t)bytes) {
					error.store(size < 0 ? errno : EIO);
					fprintf(stderr, "%s returned size %lld, expected %llu\n",
					    seek ? "lseek" : "fstat", (long long)size,
					    (unsigned long long)bytes);
					break;
				}
				if (o.metadata == "mixed")
					seek = !seek;
				remaining = reads_per_seek;
			} else {
				auto n = pfs_pread(read_fd, buf, len, off);
				after = Clock::now();
				bool valid = n == (ssize_t)len;
				for (size_t i = 0; valid && i < len; i += page) {
					auto tag = magic ^ (off + i);
					valid = buf[i / 8] == tag && buf[(i + page) / 8 - 1] == ~tag;
				}
				if (!valid) {
					error.store(n < 0 ? errno : EIO);
					fprintf(stderr, "Bad read at offset %llu, got %zd bytes\n",
					    (unsigned long long)off, n);
					break;
				}
			}
			if (after >= begin && after < end)
				(seek_due ? seeks : results)[id].record(
				    duration_cast<nanoseconds>(after - before).count());
		}
		if (own_fd >= 0 && pfs_close(own_fd) < 0)
			error.store(errno);
	};
	threads.reserve(clients);
	try {
		for (unsigned i = 0; i < clients; ++i)
			threads.emplace_back(reader, i);
	} catch (...) {
		error.store(EAGAIN);
		start.count_down();
		for (auto &t : threads)
			t.join();
		throw;
	}
	ready.wait();
	begin = Clock::now() + seconds(o.warmup);
	end = begin + seconds(o.duration);
	start.count_down();
	for (auto &t : threads)
		t.join();
	check_stop();
	if (error.load())
		throw std::system_error(error.load(), std::generic_category(),
		    metadata ? "metadata sweep" : mix ? "read and seek sweep" : "pfs_pread");
	auto total = combine(results);
	if (!total.count)
		throw std::runtime_error("no complete operations in timed window");
	double rate = double(total.count) / o.duration;
	printf("%u,%u,%u,%u,%llu,%.1f,%.2f",
	    repeat, clients, groups, o.duration, (unsigned long long)total.count,
	    rate, metadata ? 0.0 : rate * len / MiB);
	print_latency(total);
	if (mix) {
		auto sizes = combine(seeks);
		double seek_rate = double(sizes.count) / o.duration;
		printf(",%u,%.1f,%llu,%.1f", reads_per_seek, rate + seek_rate,
		    (unsigned long long)sizes.count, seek_rate);
		print_latency(sizes);
	}
	putchar('\n');
	fflush(stdout);
}

void sweep(const Options &o, const Dataset &data)
{
	Mount reader(o, PFS_RD);
	reader.fd = checked(pfs_open(data.path.c_str(), O_RDONLY, 0), "open replica");
	struct stat st;
	checked(pfs_fstat(reader.fd, &st), "replica pfs_fstat");
	if (st.st_size <= 0 || st.st_size % page || (data.created &&
	    (st.st_ino != data.ino || st.st_size != off_t(o.size_mib) * MiB)))
		throw std::runtime_error("unexpected replica file or size");
	fprintf(stderr, "Reading %s (%llu MiB)\n", data.path.c_str(),
	    (unsigned long long)(st.st_size / MiB));
	if (o.scan_kib)
		fprintf(stderr, "Sequential reads of %u KiB\n", o.scan_kib);
	if (!o.metadata.empty())
		fprintf(stderr, "Metadata size checks (%s)\n", o.metadata.c_str());
	printf("repeat,clients,groups,seconds,%s,MiB_s,avg_us,p50_us,p95_us,p99_us",
	    o.metadata.empty() ? "reads,reads_s" : "ops,ops_s");
	auto ratios = o.reads_per_seek;
	if (ratios.empty())
		ratios.push_back(0);
	else
		printf(",reads_per_seek,ops_s,seeks,seeks_s,seek_avg_us,seek_p50_us,seek_p95_us,seek_p99_us");
	putchar('\n');
	for (unsigned rep = 1; rep <= o.repeats; ++rep) {
		for (auto clients : o.clients) {
			for (auto groups : o.groups) {
				check_stop();
				if (pfs_option_set("wakeup_concurrency", groups) != 0)
					throw std::runtime_error("cannot set wakeup_concurrency");
				for (auto ratio : ratios) {
					check_stop();
					fprintf(stderr, "Sweep %u, %u clients, %u groups, reads_per_seek=%u\n",
					    rep, clients, groups, ratio);
					point(o, data.path, reader.fd, st.st_size, rep, clients, groups, ratio);
				}
			}
		}
	}
	reader.finish();
}
} // namespace

int main(int argc, char **argv)
{
	if (argc < 2 || std::string_view(argv[1]) == "--help") {
		usage();
		return argc < 2 ? 2 : 0;
	}
	std::signal(SIGINT, [](int) { interrupted.store(true); });
	std::signal(SIGTERM, [](int) { interrupted.store(true); });
	try {
		auto o = parse(argc, argv);
		Dataset data{o.reuse};
		try {
			if (data.path.empty()) {
				data.path = "/" + o.pbd + "/replica-bench-" +
				    std::to_string(getpid()) + "-" +
				    std::to_string(Clock::now().time_since_epoch().count());
				data.prepare(o);
			}
			sweep(o, data);
		} catch (const std::exception &e) {
			fprintf(stderr, "Sweep failed, %s\n", e.what());
			data.cleanup(o);
			return 1;
		}
		data.cleanup(o);
		return 0;
	} catch (const std::exception &e) {
		fprintf(stderr, "%s\n", e.what());
		return 1;
	}
}
