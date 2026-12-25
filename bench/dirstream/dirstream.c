/*
 * dirstream — read every file in one directory, write it as one raw stream.
 *
 *   dirstream [options] DIR OUT
 *
 * DIR is not entered recursively. OUT must not exist; /dev/null discards the
 * data, which measures everything but writing. OUT is a bare stream of file
 * contents, optionally zstd-compressed: no names, no index. See README.md.
 *
 * plan   list DIR, then open every file in inode order to get its size and its
 *        place on disk (FIEMAP). Cut the files into pieces, sort those by disk
 *        address, and give each its place in the stream. That fixes the whole
 *        output before a byte of data is read.
 * copy   reader threads take the pieces in order and pread each one straight
 *        into its place in a ring of blocks. With -z, a pool of compressors
 *        turns each full block into one zstd frame. One writer writes the
 *        blocks, or the frames, in order. The ring bounds memory, and stalls
 *        whichever side is ahead.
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
#include <zstd.h>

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

static size_t g_block = 4u << 20, g_ring;
static uint64_t g_split;
static unsigned g_readers = 32;
static int g_direct = 1;
static int g_level;			/* zstd level; 0: do not compress */
static unsigned g_ncomp;		/* compressor threads */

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
static pthread_cond_t g_packed = PTHREAD_COND_INITIALIZER;
static atomic_ullong g_readwait, g_compwait;	/* ns, summed over the threads */

/* With -z, beside each slot: the frame made from its block. */
static uint8_t *g_frames;
static size_t g_framecap, *g_framelen;
static atomic_size_t *g_frameof;	/* 1 + the block whose frame this is */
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
			pthread_cond_broadcast(&g_filled);
			pthread_mutex_unlock(&g_mu);
		}
	}
	if (fd >= 0)
		close(fd);
	return NULL;
}

/* ---- compressors: one block in, one frame out ---- */

static atomic_size_t g_nextblock;

/* Block b has a slot, and every byte of it has been read. */
static int block_full(size_t b)
{
	return b < atomic_load(&g_written) + g_slots && !atomic_load(&g_left[b % g_slots]);
}

static void *compressor(void *arg)
{
	(void)arg;
	ZSTD_CCtx *z = ZSTD_createCCtx();
	if (!z || ZSTD_isError(ZSTD_CCtx_setParameter(z, ZSTD_c_compressionLevel, g_level)) ||
	    ZSTD_isError(ZSTD_CCtx_setParameter(z, ZSTD_c_checksumFlag, 1))) {
		errno = 0;
		die("zstd: cannot set up level %d", g_level);
	}
	for (size_t b; (b = atomic_fetch_add(&g_nextblock, 1)) < g_nblocks;) {
		size_t slot = b % g_slots;
		if (!block_full(b)) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (!block_full(b))
				pthread_cond_wait(&g_filled, &g_mu);
			pthread_mutex_unlock(&g_mu);
			atomic_fetch_add(&g_compwait, now_ns() - t0);
		}
		size_t n = ZSTD_compress2(z, g_frames + slot * g_framecap, g_framecap, g_buf + slot * g_block, block_len(b));
		if (ZSTD_isError(n)) {
			errno = 0;
			die("zstd: %s", ZSTD_getErrorName(n));
		}
		g_framelen[slot] = n;
		pthread_mutex_lock(&g_mu);
		atomic_store(&g_frameof[slot], b + 1);
		pthread_cond_signal(&g_packed);
		pthread_mutex_unlock(&g_mu);
	}
	ZSTD_freeCCtx(z);
	return NULL;
}

/* ---- writer ---- */

static int g_discard;

static uint64_t g_written_bytes;	/* in the output files */

/* numbered: OUT.001 and so on, not OUT. want: bytes to reserve, if they fit. */
static int part_open(size_t part, int numbered, uint64_t want)
{
	char *name;
	if ((numbered ? asprintf(&name, "%s.%03zu", g_out, part + 1) : asprintf(&name, "%s", g_out)) < 0)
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
	struct statvfs v;
	if (g_level && (fstatvfs(fd, &v) || (uint64_t)v.f_bavail * v.f_frsize < want))
		want = 0;	/* a guess at the size: if there is no room for it, the frames may still fit */
	if (want && fallocate(fd, 0, 0, (off_t)want) && errno != EOPNOTSUPP && errno != ENOSYS)
		die("%s: reserving %" PRIu64 " bytes", name, want);
	return fd;
}

static void part_close(int fd, size_t part, uint64_t size)
{
	uint64_t t0 = now_ns();
	if (ftruncate(fd, (off_t)size) || fsync(fd) || close(fd))
		die("%s", g_parts[part]);
	g_written_bytes += size;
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

/* Block b is out: its slot is block b + g_slots's from now on. */
static void release(size_t b)
{
	if (b + g_slots < g_nblocks)
		atomic_store(&g_left[b % g_slots], block_len(b + g_slots));
	pthread_mutex_lock(&g_mu);
	atomic_store(&g_written, b + 1);
	pthread_cond_broadcast(&g_freed);
	if (g_level)	/* a compressor may be waiting for the block that now has this slot */
		pthread_cond_broadcast(&g_filled);
	pthread_mutex_unlock(&g_mu);
}

/* O_DIRECT needs whole ALIGNs: pad p, which has room; part_close cuts it off. */
static void write_padded(int fd, uint8_t *p, size_t n, uint64_t off)
{
	size_t pad = (ALIGN - n % ALIGN) % ALIGN;
	memset(p + n, 0, pad);
	write_full(fd, p, n + pad, off);
}

static void write_blocks(void)
{
	const size_t per = g_split / g_block;
	int fd = -1;
	for (size_t b = 0; b < g_nblocks; b++) {
		size_t slot = b % g_slots;
		if (!block_full(b)) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (!block_full(b))
				pthread_cond_wait(&g_filled, &g_mu);
			pthread_mutex_unlock(&g_mu);
			g_writewait += now_ns() - t0;
		}
		if (!g_discard) {
			size_t part = b / per;
			uint64_t left = g_total - (uint64_t)part * g_split, size = left < g_split ? left : g_split;
			if (b % per == 0)
				fd = part_open(part, g_nblocks > per, size);
			write_padded(fd, g_buf + slot * g_block, block_len(b), (uint64_t)(b % per) * g_block);
			if (b % per == per - 1 || b + 1 == g_nblocks)
				part_close(fd, part, size);
		}
		release(b);
	}
}

/*
 * Frames have any length, so they are gathered into whole blocks for writing.
 * A part ends between frames, so each part is a valid .zst file by itself.
 */
static void write_frames(void)
{
	/* If even incompressible data fits in one part, call it OUT; else number them. */
	const int numbered = (uint64_t)g_nblocks * g_framecap > g_split;
	uint8_t *w;
	if (posix_memalign((void **)&w, ALIGN, g_block))
		die("out of memory");
	size_t part = 0, fill = 0;
	uint64_t off = 0;	/* in this part, of w[0] */
	int fd = -1;
	for (size_t b = 0; b < g_nblocks; b++) {
		size_t slot = b % g_slots;
		if (atomic_load(&g_frameof[slot]) != b + 1) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (atomic_load(&g_frameof[slot]) != b + 1)
				pthread_cond_wait(&g_packed, &g_mu);
			pthread_mutex_unlock(&g_mu);
			g_writewait += now_ns() - t0;
		}
		const uint8_t *p = g_frames + slot * g_framecap;
		size_t n = g_framelen[slot];
		if (g_discard) {
			g_written_bytes += n;
			release(b);
			continue;
		}
		if (fd >= 0 && off + fill + n > g_split) {
			write_padded(fd, w, fill, off);
			part_close(fd, part++, off + fill);
			fd = -1;
		}
		if (fd < 0) {
			uint64_t left = g_total - (uint64_t)b * g_block;
			fd = part_open(part, numbered, left < g_split ? left : g_split);
			off = fill = 0;
		}
		while (n) {
			size_t m = n < g_block - fill ? n : g_block - fill;
			memcpy(w + fill, p, m);
			p += m;
			n -= m;
			if ((fill += m) == g_block) {
				write_full(fd, w, g_block, off);
				off += g_block;
				fill = 0;
			}
		}
		release(b);
	}
	if (fd >= 0) {
		write_padded(fd, w, fill, off);
		part_close(fd, part, off + fill);
	}
	free(w);
	/* It did fit in one part after all. A signal now finds a complete OUT, and leaves it. */
	if (numbered && atomic_load(&g_nparts) == 1 && renameat2(AT_FDCWD, g_parts[0], AT_FDCWD, g_out, RENAME_NOREPLACE))
		fprintf(stderr, "dirstream: %s keeps its number: %s\n", g_parts[0], strerror(errno));
}

static void *writer(void *arg)
{
	(void)arg;
	if (!g_discard)
		g_parts = xrealloc(NULL, (g_nblocks + 1) * sizeof *g_parts);
	if (!g_discard && !g_total)
		part_close(part_open(0, 0, 0), 0, 0);
	if (g_level)
		write_frames();
	else
		write_blocks();
	return NULL;
}

static void *compress_all(void *arg)
{
	(void)arg;
	run_threads(g_ncomp, compressor, NULL, 0);
	return NULL;
}

static void copy(void)
{
	g_nblocks = (g_total + g_block - 1) / g_block;
	if (g_level)
		g_framecap = (ZSTD_compressBound(g_block) + ALIGN - 1) / ALIGN * ALIGN;
	g_slots = g_ring / (g_block + g_framecap);
	if (g_slots > g_nblocks)
		g_slots = g_nblocks ? g_nblocks : 1;
	g_buf = mmap(NULL, g_slots * g_block, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g_buf == MAP_FAILED)
		die("ring of %zu bytes", g_slots * g_block);
	madvise(g_buf, g_slots * g_block, MADV_HUGEPAGE);
	g_left = xrealloc(NULL, g_slots * sizeof *g_left);
	for (size_t i = 0; i < g_slots; i++)
		atomic_init(&g_left[i], i < g_nblocks ? block_len(i) : 0);
	if (g_level) {
		g_frames = mmap(NULL, g_slots * g_framecap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (g_frames == MAP_FAILED)
			die("ring of %zu bytes", g_slots * g_framecap);
		madvise(g_frames, g_slots * g_framecap, MADV_HUGEPAGE);
		g_framelen = xrealloc(NULL, g_slots * sizeof *g_framelen);
		g_frameof = xrealloc(NULL, g_slots * sizeof *g_frameof);
		for (size_t i = 0; i < g_slots; i++)
			atomic_init(&g_frameof[i], 0);
	}
	pthread_t w, z;
	if ((errno = pthread_create(&w, NULL, writer, NULL)) ||
	    (g_level && (errno = pthread_create(&z, NULL, compress_all, NULL))))
		die("pthread_create");
	run_threads(g_readers, reader, NULL, 0);
	if (g_level)
		pthread_join(z, NULL);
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
	fputs("usage: dirstream [options] DIR OUT      (OUT /dev/null: do everything but write)\n"
	      "  -z N      compress with zstd at level N, 1 to 19; try 1 first\n"
	      "  -c N      compressor threads (one per physical core)\n"
	      "  -t N      reads in flight, one thread each (32)\n"
	      "  -b SIZE   block: what one write holds (4M)\n"
	      "  -m SIZE   memory for the ring of blocks (128M; 256M with -z)\n"
	      "  -s SIZE   split the output into files of at most SIZE (just under 4G)\n"
	      "  -B        write through the page cache, not with O_DIRECT\n"
	      "  -M FILE   also write a map: which bytes of which file went where\n"
	      "SIZE takes K, M or G.\n", stderr);
	return 2;
}

/*
 * Physical cores, not CPUs: compressors stall on cache, which hyperthreads
 * share. On a Ryzen 5 4500 (6 cores), zstd -3 did 546 MiB/s on 6 threads and
 * 343 on 12: the same instructions, six times the cycles.
 */
static unsigned cores(void)
{
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	FILE *f = fopen("/sys/devices/system/cpu/smt/active", "re");
	if (f) {
		if (fgetc(f) == '1')
			n /= 2;
		fclose(f);
	}
	return n < 1 ? 1 : n > 1024 ? 1024 : (unsigned)n;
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
	int compress = 0, ncomp = 0;
	for (int c; (c = getopt(argc, argv, "z:c:t:b:m:s:BM:")) != -1;)
		switch (c) {
		case 'z': g_level = atoi(optarg); compress = 1; break;
		case 'c': g_ncomp = (unsigned)atoi(optarg); ncomp = 1; break;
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
	if (compress && (g_level < 1 || g_level > 19))
		die("-z must be 1 to 19");
	if (!ncomp) {
		g_ncomp = cores();
	}
	if (g_ncomp < 1 || g_ncomp > 1024 || (ncomp && !compress))
		die(compress ? "-c must be 1 to 1024" : "-c needs -z");
	if (!g_ring)
		g_ring = (compress ? 256u : 128u) << 20;
	if (g_ring < (compress ? 5 : 2) * g_block)
		die(compress ? "-m must hold at least five blocks with -z" : "-m must hold at least two blocks");
	if (compress && g_split < 2 * g_block)
		die("-s must be at least two blocks with -z");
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
		if (s && !g_level && (uint64_t)v.f_bavail * v.f_frsize < g_total)	/* compressed: only trying will tell */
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
		printf("output  discarded");
	else
		printf("output  %zu file(s), %s", atomic_load(&g_nparts), g_direct ? "O_DIRECT" : "through the page cache");
	if (g_level)
		printf("; zstd -%d made %.1f MiB, %.2f times smaller", g_level, (double)g_written_bytes / 1048576,
		       g_written_bytes ? (double)g_total / (double)g_written_bytes : 1);
	putchar('\n');
	printf("plan    %.3f s\n", plan_s);
	printf("copy    %.3f s, of which %.3f s syncing\n", copy_s, (double)g_syncns / 1e9);
	const double pct = copy_s > 0 ? 100 / 1e9 / copy_s : 0;
	printf("waits   readers for a free block %.0f%%", pct * (double)atomic_load(&g_readwait) / g_readers);
	if (g_level)
		printf(", compressors for a full one %.0f%%, writer for a frame %.0f%%\n",
		       pct * (double)atomic_load(&g_compwait) / g_ncomp, pct * (double)g_writewait);
	else
		printf(", writer for a full one %.0f%%\n", pct * (double)g_writewait);
	printf("total   %.3f s, %.0f MiB/s\n", plan_s + copy_s, mib / (plan_s + copy_s));
	if (atomic_load(&g_errors)) {
		fprintf(stderr, "dirstream: %u problem(s): the stream is incomplete\n", atomic_load(&g_errors));
		return 1;
	}
	return 0;
}
