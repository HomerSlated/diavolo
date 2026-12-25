/*
 * dirstream — read every file in one directory, write it as one raw stream.
 *
 *   dirstream [options] DIR OUT
 *
 * DIR is not entered recursively. OUT must not exist; /dev/null discards the
 * data, which measures reading alone. OUT is a bare stream of file contents:
 * no header, no names, no index. See README.md.
 *
 * plan   list DIR, then open every file in inode order to get its size and its
 *        place on disk (FIEMAP). Cut the files into pieces, sort those by disk
 *        address, and give each its place in the stream. That fixes the whole
 *        output before a byte of data is read.
 * copy   reader threads take the pieces in order and pread each one straight
 *        into its place in a ring of blocks. One writer writes whole blocks,
 *        in order. The ring bounds memory, and stalls whichever side is ahead.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "../levelup/sort/radix.h"

#define PIECE	((uint64_t)1 << 20)	/* most bytes in one read */
#define ALIGN	4096u			/* O_DIRECT: buffers, offsets and lengths */

typedef struct {
	uint64_t ino, size;
	size_t name;		/* offset in g_names */
	int ok;			/* a regular file we could open */
} file_t;

typedef struct {
	uint64_t phys;		/* disk address: only ever used to sort */
	uint64_t foff;		/* where in the file */
	uint64_t soff;		/* where in the stream */
	uint32_t len;
	uint32_t file;
} piece_t;

typedef struct { piece_t *p; size_t n, cap; } vec_t;

#define PHYS(x) ((x).phys)
RADIX_DEFINE(sort_pieces, piece_t, PHYS)
#define INO(x) ((x).ino)
RADIX_DEFINE(sort_files, file_t, INO)

static size_t g_block = 4u << 20, g_ring = 128u << 20;
static uint64_t g_split;
static unsigned g_readers = 32;
static int g_direct = 1;

static int g_dir;
static char *g_names;
static size_t g_nnames, g_capnames;
static file_t *g_files;
static size_t g_nfiles, g_capfiles;
static piece_t *g_pc;
static size_t g_npc;
static uint64_t g_total;
static atomic_uint g_errors, g_nomap;

/* ---- failure: a half-written stream is no use, so remove it ---- */

static const char *g_out;
static char **g_parts;			/* names of the output files made so far */
static atomic_size_t g_nparts;

static void remove_parts(void)		/* also called from a signal handler */
{
	for (size_t i = 0; i < atomic_load(&g_nparts); i++)
		unlink(g_parts[i]);
}

static _Noreturn void die(const char *fmt, ...)
{
	int e = errno;
	va_list ap;
	va_start(ap, fmt);
	fputs("dirstream: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (e)
		fprintf(stderr, ": %s", strerror(e));
	fputc('\n', stderr);
	remove_parts();
	_exit(2);
}

static void on_signal(int sig)
{
	remove_parts();
	_exit(128 + sig);
}

/* A file we could not read, or not all of: say so, carry on, exit 1. */
static void complain(const char *name, const char *what)
{
	atomic_fetch_add(&g_errors, 1);
	fprintf(stderr, "dirstream: %s: %s\n", name, what);
}

static void *xrealloc(void *p, size_t n)
{
	if (!(p = realloc(p, n ? n : 1)))
		die("out of memory");
	return p;
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void run_threads(unsigned n, void *(*fn)(void *), void *args, size_t argsz)
{
	pthread_t *t = xrealloc(NULL, n * sizeof *t);
	for (unsigned i = 0; i < n; i++)
		if ((errno = pthread_create(&t[i], NULL, fn, (char *)args + i * argsz)))
			die("pthread_create");
	for (unsigned i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	free(t);
}

/* ---- plan ---- */

static uint64_t g_skipped;

static void list_dir(void)
{
	int fd = dup(g_dir);
	DIR *d = fd < 0 ? NULL : fdopendir(fd);
	if (!d)
		die("opendir");
	struct dirent *e;
	while (errno = 0, (e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (e->d_type != DT_REG && e->d_type != DT_UNKNOWN) {
			g_skipped++;
			continue;
		}
		size_t n = strlen(e->d_name) + 1;
		if (g_nnames + n > g_capnames)
			g_names = xrealloc(g_names, g_capnames = (g_capnames + n) * 2);
		if (g_nfiles == g_capfiles)
			g_files = xrealloc(g_files, (g_capfiles = g_capfiles ? g_capfiles * 2 : 1024) * sizeof *g_files);
		memcpy(g_names + g_nnames, e->d_name, n);
		g_files[g_nfiles++] = (file_t){ .ino = e->d_ino, .name = g_nnames };
		g_nnames += n;
	}
	if (errno)
		die("readdir");
	closedir(d);
	if (g_nfiles > UINT32_MAX)
		die("too many files");
	file_t *tmp = xrealloc(NULL, g_nfiles * sizeof *tmp);
	sort_files(g_files, g_nfiles, tmp);
	free(tmp);
}

/* O_NONBLOCK: never hang on a FIFO. O_NOATIME, where allowed: leave no trace. */
static int open_file(const file_t *f)
{
	const int fl = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
	int fd = openat(g_dir, g_names + f->name, fl | O_NOATIME);
	if (fd < 0 && errno == EPERM)
		fd = openat(g_dir, g_names + f->name, fl);
	return fd;
}

/* Bytes [from, to) of a file; mapped ones start at phys, a hole sorts at phys. */
static void add_range(vec_t *v, uint32_t file, uint64_t from, uint64_t to, uint64_t phys, int mapped)
{
	while (from < to) {
		uint64_t n = to - from < PIECE ? to - from : PIECE;
		if (v->n == v->cap)
			v->p = xrealloc(v->p, (v->cap = v->cap ? v->cap * 2 : 1024) * sizeof *v->p);
		v->p[v->n++] = (piece_t){ .phys = phys, .foff = from, .len = (uint32_t)n, .file = file };
		from += n;
		if (mapped)
			phys += n;
	}
}

/*
 * The size decides what is read; the map only decides in what order. So a
 * missing, stale or odd map can cost speed, never data. Holes read as zeros.
 */
static void plan_file(vec_t *v, uint32_t file, int fd)
{
	enum { NEXT = 64 };
	union {
		struct fiemap m;
		char space[sizeof(struct fiemap) + NEXT * sizeof(struct fiemap_extent)];
	} u;
	const uint64_t size = g_files[file].size;
	uint64_t pos = 0, phys = g_files[file].ino;	/* without a map: inode order */
	for (int last = 0; pos < size && !last;) {
		memset(&u.m, 0, sizeof u.m);
		u.m.fm_start = pos;
		u.m.fm_length = size - pos;
		u.m.fm_flags = FIEMAP_FLAG_SYNC;	/* or data just written has no address yet */
		u.m.fm_extent_count = NEXT;
		if (ioctl(fd, FS_IOC_FIEMAP, &u.m)) {
			atomic_fetch_add(&g_nomap, 1);
			break;
		}
		last = u.m.fm_mapped_extents < NEXT;
		for (uint32_t i = 0; i < u.m.fm_mapped_extents; i++) {
			const struct fiemap_extent *e = &u.m.fm_extents[i];
			uint64_t a = e->fe_logical, b = a + e->fe_length, p = e->fe_physical;
			if (b > size)
				b = size;
			if (a < pos) {			/* starts before what is still to do */
				p += pos - a;
				a = pos;
			}
			if (a >= b)
				continue;
			add_range(v, file, pos, a, p, 0);
			add_range(v, file, a, b, p, 1);
			pos = b;
			phys = p + (b - a);
		}
		if (!last && !u.m.fm_mapped_extents)
			break;
	}
	add_range(v, file, pos, size, phys, 0);
}

static atomic_size_t g_nextfile;

static void *planner(void *arg)
{
	vec_t *v = arg;
	for (size_t i; (i = atomic_fetch_add(&g_nextfile, 1)) < g_nfiles;) {
		file_t *f = &g_files[i];
		struct stat st;
		int fd = open_file(f);
		if (fd < 0 || fstat(fd, &st)) {
			complain(g_names + f->name, strerror(errno));
		} else if (S_ISREG(st.st_mode)) {
			f->ok = 1;
			f->size = (uint64_t)st.st_size;
			plan_file(v, (uint32_t)i, fd);
		}
		if (fd >= 0)
			close(fd);
	}
	return NULL;
}

static void plan(void)
{
	list_dir();
	vec_t *v = calloc(g_readers, sizeof *v);
	if (!v)
		die("out of memory");
	run_threads(g_readers, planner, v, sizeof *v);
	size_t n = 0;
	for (unsigned i = 0; i < g_readers; i++)
		n += v[i].n;
	piece_t *all = xrealloc(NULL, n * sizeof *all), *tmp = xrealloc(NULL, n * sizeof *tmp);
	n = 0;
	for (unsigned i = 0; i < g_readers; i++) {
		if (v[i].n)
			memcpy(all + n, v[i].p, v[i].n * sizeof *all);
		n += v[i].n;
		free(v[i].p);
	}
	free(v);
	sort_pieces(all, n, tmp);
	free(tmp);

	/* Lay the pieces end to end, cut wherever a block ends. */
	for (size_t i = 0; i < n; i++)
		g_total += all[i].len;
	g_pc = xrealloc(NULL, (n + g_total / g_block + 1) * sizeof *g_pc);
	uint64_t s = 0;
	for (size_t i = 0; i < n; i++) {
		piece_t p = all[i];
		while (p.len) {
			uint64_t room = g_block - s % g_block;
			piece_t q = p;
			q.soff = s;
			if (q.len > room)
				q.len = (uint32_t)room;
			g_pc[g_npc++] = q;
			s += q.len;
			p.foff += q.len;
			p.len -= q.len;
		}
	}
	free(all);
}

/* ---- the ring: block b lives in slot b % g_slots until it is written ---- */

static uint8_t *g_buf;
static size_t g_slots, g_nblocks;
static atomic_size_t *g_left;		/* per slot: bytes still to be read into it */
static atomic_size_t g_written;		/* blocks written, so slots free again */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_filled = PTHREAD_COND_INITIALIZER, g_freed = PTHREAD_COND_INITIALIZER;
static atomic_ullong g_readwait;	/* ns, summed over the readers */
static uint64_t g_writewait, g_syncns;

static size_t block_len(size_t b)
{
	uint64_t left = g_total - (uint64_t)b * g_block;
	return left < g_block ? (size_t)left : g_block;
}

static atomic_size_t g_nextpiece;

static void *reader(void *arg)
{
	(void)arg;
	int fd = -1;
	uint32_t cur = UINT32_MAX;
	for (size_t i; (i = atomic_fetch_add(&g_nextpiece, 1)) < g_npc;) {
		const piece_t *p = &g_pc[i];
		const file_t *f = &g_files[p->file];
		size_t b = p->soff / g_block, slot = b % g_slots;
		if (b >= atomic_load(&g_written) + g_slots) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (b >= atomic_load(&g_written) + g_slots)
				pthread_cond_wait(&g_freed, &g_mu);
			pthread_mutex_unlock(&g_mu);
			atomic_fetch_add(&g_readwait, now_ns() - t0);
		}
		uint8_t *dst = g_buf + slot * g_block + p->soff % g_block;
		size_t got = 0;
		if (cur != p->file) {
			if (fd >= 0)
				close(fd);
			cur = p->file;
			if ((fd = open_file(f)) >= 0)
				posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);	/* we choose the order, not readahead */
		}
		errno = 0;
		while (fd >= 0 && got < p->len) {
			ssize_t r = pread(fd, dst + got, p->len - got, (off_t)(p->foff + got));
			if (r < 0 && errno == EINTR)
				continue;
			if (r <= 0)
				break;
			got += (size_t)r;
		}
		if (got < p->len) {
			complain(g_names + f->name, errno ? strerror(errno) : "shrank while being read; zeros written instead");
			memset(dst + got, 0, p->len - got);
		}
		if (atomic_fetch_sub(&g_left[slot], p->len) == p->len) {
			pthread_mutex_lock(&g_mu);
			pthread_cond_signal(&g_filled);
			pthread_mutex_unlock(&g_mu);
		}
	}
	if (fd >= 0)
		close(fd);
	return NULL;
}

/* ---- writer ---- */

static int g_discard;

static int part_open(size_t part, size_t nparts)
{
	char *name;
	if ((nparts > 1 ? asprintf(&name, "%s.%03zu", g_out, part + 1) : asprintf(&name, "%s", g_out)) < 0)
		die("out of memory");
	const int fl = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
	int fd = open(name, fl | (g_direct ? O_DIRECT : 0), 0666);
	if (fd < 0 && errno == EINVAL && g_direct) {	/* no O_DIRECT here; the file may have been made */
		g_direct = 0;
		unlink(name);
		fd = open(name, fl, 0666);
	}
	if (fd < 0)
		die("%s", name);
	g_parts[part] = name;
	atomic_store(&g_nparts, part + 1);
	uint64_t left = g_total - part * g_split, len = left < g_split ? left : g_split;
	if (len && fallocate(fd, 0, 0, (off_t)len) && errno != EOPNOTSUPP && errno != ENOSYS)
		die("%s: reserving %" PRIu64 " bytes", name, len);
	return fd;
}

static void part_close(int fd, size_t part)
{
	uint64_t left = g_total - part * g_split, t0 = now_ns();
	if (ftruncate(fd, (off_t)(left < g_split ? left : g_split)) || fsync(fd) || close(fd))
		die("%s", g_parts[part]);
	g_syncns += now_ns() - t0;
}

static void write_full(int fd, const uint8_t *p, size_t n, uint64_t off)
{
	while (n) {
		ssize_t r = pwrite(fd, p, n, (off_t)off);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno == EINVAL && g_direct) {
			g_direct = 0;
			if (fcntl(fd, F_SETFL, 0))
				die("fcntl");
			continue;
		}
		if (r <= 0)
			die("write");
		p += r;
		off += (uint64_t)r;
		n -= (size_t)r;
	}
}

static void *writer(void *arg)
{
	(void)arg;
	const size_t per = g_split / g_block, nparts = g_total ? (g_nblocks + per - 1) / per : 1;
	int fd = -1;
	if (!g_discard)
		g_parts = xrealloc(NULL, nparts * sizeof *g_parts);
	if (!g_discard && !g_total)
		part_close(part_open(0, 1), 0);
	for (size_t b = 0; b < g_nblocks; b++) {
		size_t slot = b % g_slots, n = block_len(b);
		if (atomic_load(&g_left[slot])) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (atomic_load(&g_left[slot]))
				pthread_cond_wait(&g_filled, &g_mu);
			pthread_mutex_unlock(&g_mu);
			g_writewait += now_ns() - t0;
		}
		if (!g_discard) {
			uint8_t *p = g_buf + slot * g_block;
			if (b % per == 0)
				fd = part_open(b / per, nparts);
			size_t pad = (ALIGN - n % ALIGN) % ALIGN;	/* last block only; part_close cuts it off */
			memset(p + n, 0, pad);
			write_full(fd, p, n + pad, (uint64_t)(b % per) * g_block);
			if (b % per == per - 1 || b + 1 == g_nblocks)
				part_close(fd, b / per);
		}
		if (b + g_slots < g_nblocks)
			atomic_store(&g_left[slot], block_len(b + g_slots));
		pthread_mutex_lock(&g_mu);
		atomic_store(&g_written, b + 1);
		pthread_cond_broadcast(&g_freed);
		pthread_mutex_unlock(&g_mu);
	}
	return NULL;
}

static void copy(void)
{
	g_nblocks = (g_total + g_block - 1) / g_block;
	g_slots = g_ring / g_block;
	if (g_slots > g_nblocks)
		g_slots = g_nblocks ? g_nblocks : 1;
	g_buf = mmap(NULL, g_slots * g_block, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g_buf == MAP_FAILED)
		die("ring of %zu bytes", g_slots * g_block);
	madvise(g_buf, g_slots * g_block, MADV_HUGEPAGE);
	g_left = xrealloc(NULL, g_slots * sizeof *g_left);
	for (size_t i = 0; i < g_slots; i++)
		atomic_init(&g_left[i], i < g_nblocks ? block_len(i) : 0);
	pthread_t w;
	if ((errno = pthread_create(&w, NULL, writer, NULL)))
		die("pthread_create");
	run_threads(g_readers, reader, NULL, 0);
	pthread_join(w, NULL);
}

/* The new names are only durable once their directory is synced too. */
static void sync_outdir(void)
{
	char *s = strdup(g_out), *slash = s ? strrchr(s, '/') : NULL;
	if (!s)
		die("out of memory");
	if (slash)
		slash[slash == s] = 0;
	int fd = open(slash ? s : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || (fsync(fd) && errno != EINVAL))
		die("syncing the output directory");
	close(fd);
	free(s);
}

/* ---- main ---- */

static void write_map(const char *path)
{
	FILE *o = fopen(path, "wx");
	if (!o)
		die("%s", path);
	fputs("# stream_offset\tfile_offset\tlength\tinode\tname (\\xHH: control characters and backslash)\n", o);
	for (size_t i = 0; i < g_npc; i++) {
		const file_t *f = &g_files[g_pc[i].file];
		fprintf(o, "%" PRIu64 "\t%" PRIu64 "\t%" PRIu32 "\t%" PRIu64 "\t", g_pc[i].soff, g_pc[i].foff, g_pc[i].len, f->ino);
		for (const unsigned char *c = (const unsigned char *)g_names + f->name; *c; c++)
			if (*c < 0x20 || *c == '\\' || *c == 0x7f)
				fprintf(o, "\\x%02x", *c);
			else
				fputc(*c, o);
		fputc('\n', o);
	}
	if (fclose(o))
		die("%s", path);
}

static int usage(void)
{
	fputs("usage: dirstream [options] DIR OUT      (OUT /dev/null: read only, write nothing)\n"
	      "  -t N      reads in flight, one thread each (32)\n"
	      "  -b SIZE   block: what one write holds (4M)\n"
	      "  -m SIZE   memory for the ring of blocks (128M)\n"
	      "  -s SIZE   split the output into files of at most SIZE (just under 4G)\n"
	      "  -B        write through the page cache, not with O_DIRECT\n"
	      "  -M FILE   also write a map: which bytes of which file went where\n"
	      "SIZE takes K, M or G.\n", stderr);
	return 2;
}

static uint64_t size_arg(const char *s)
{
	char *end;
	errno = 0;
	unsigned long long n = strtoull(s, &end, 10);
	int sh = *end == 'K' ? 10 : *end == 'M' ? 20 : *end == 'G' ? 30 : 0;
	if (end == s || *s == '-' || errno || end[sh != 0] || n > UINT64_MAX >> 1 >> sh || !n) {
		errno = 0;
		die("bad size: %s", s);
	}
	return n << sh;
}

int main(int argc, char **argv)
{
	const char *map = NULL;
	for (int c; (c = getopt(argc, argv, "t:b:m:s:BM:")) != -1;)
		switch (c) {
		case 't': g_readers = (unsigned)atoi(optarg); break;
		case 'b': g_block = size_arg(optarg); break;
		case 'm': g_ring = size_arg(optarg); break;
		case 's': g_split = size_arg(optarg); break;
		case 'B': g_direct = 0; break;
		case 'M': map = optarg; break;
		default: return usage();
		}
	if (argc - optind != 2)
		return usage();
	if (!g_split)	/* the most blocks that stay under 4 GiB, FAT32's limit */
		g_split = (((uint64_t)4 << 30) - 1) / g_block * g_block;
	errno = 0;
	if (g_readers < 1 || g_readers > 1024)
		die("-t must be 1 to 1024");
	if (g_block % ALIGN || g_block > (1u << 30))
		die("-b must be a multiple of 4K, and at most 1G");
	if (g_ring < 2 * g_block)
		die("-m must hold at least two blocks");
	if (!g_split || g_split % g_block)
		die("-s must be a multiple of the block size");
	g_out = argv[optind + 1];
	g_discard = !strcmp(g_out, "/dev/null");
	if ((g_dir = open(argv[optind], O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		die("%s", argv[optind]);
	struct stat st;
	if (!g_discard && !lstat(g_out, &st)) {
		errno = EEXIST;
		die("%s", g_out);
	}

	uint64_t t0 = now_ns();
	plan();
	uint64_t t1 = now_ns();
	if (!g_discard) {
		char *s = strdup(g_out), *slash = s ? strrchr(s, '/') : NULL;
		struct statvfs v;
		if (slash)
			slash[slash == s] = 0;
		if (s && statvfs(slash ? s : ".", &v))
			die("%s", slash ? s : ".");
		errno = 0;
		if (s && (uint64_t)v.f_bavail * v.f_frsize < g_total)
			die("needs %" PRIu64 " MiB, but the destination has %" PRIu64 " MiB free",
			    g_total >> 20, ((uint64_t)v.f_bavail * v.f_frsize) >> 20);
		free(s);
		struct sigaction sa = { .sa_handler = on_signal };
		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGHUP, &sa, NULL);
	}
	if (map)
		write_map(map);
	uint64_t t2 = now_ns();
	copy();
	if (!g_discard) {
		uint64_t t = now_ns();
		sync_outdir();
		g_syncns += now_ns() - t;
	}
	uint64_t t3 = now_ns();

	size_t nf = 0;
	for (size_t i = 0; i < g_nfiles; i++)
		nf += (size_t)g_files[i].ok;
	double plan_s = (double)(t1 - t0) / 1e9, copy_s = (double)(t3 - t2) / 1e9, mib = (double)g_total / 1048576;
	printf("files   %zu (%.1f MiB) in %zu pieces; %" PRIu64 " other entries skipped\n", nf, mib, g_npc, g_skipped);
	if (g_nomap)
		printf("        %u files gave no disk address, so were read in inode order\n", atomic_load(&g_nomap));
	if (g_discard)
		printf("output  discarded\n");
	else
		printf("output  %zu file(s), %s\n", atomic_load(&g_nparts), g_direct ? "O_DIRECT" : "through the page cache");
	printf("plan    %.3f s\n", plan_s);
	printf("copy    %.3f s, of which %.3f s syncing\n", copy_s, (double)g_syncns / 1e9);
	printf("waits   readers for a free block %.0f%%, writer for a full one %.0f%%\n",
	       copy_s > 0 ? 100 * (double)atomic_load(&g_readwait) / 1e9 / copy_s / g_readers : 0,
	       copy_s > 0 ? 100 * (double)g_writewait / 1e9 / copy_s : 0);
	printf("total   %.3f s, %.0f MiB/s\n", plan_s + copy_s, mib / (plan_s + copy_s));
	if (atomic_load(&g_errors)) {
		fprintf(stderr, "dirstream: %u problem(s): the stream is incomplete\n", atomic_load(&g_errors));
		return 1;
	}
	return 0;
}
