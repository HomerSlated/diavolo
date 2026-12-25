/*
 * dirstream — read every file in one directory, write it as one raw stream.
 *
 *   dirstream [options] DIR OUT
 *
 * DIR is not entered recursively. OUT must not exist; /dev/null discards the
 * data, which measures everything but writing. OUT is a bare stream of file
 * contents, optionally zstd-compressed. With -i an index follows it, and
 * unstream can restore the files. See README.md.
 *
 * plan   list DIR, then open every file in inode order to get its size and its
 *        place on disk (FIEMAP). Cut the files into pieces, sort those by disk
 *        address, and pack them into blocks. That fixes the whole stream
 *        before a byte of data is read.
 * copy   reader threads take the pieces in order and pread each one straight
 *        into its place in a ring of blocks. With -H, the reader also hashes
 *        it, and whoever hashes a file's last piece finishes that file's
 *        BLAKE3. With -z, a pool of compressors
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
#include <stddef.h>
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

#include "archive.h"
#include "filehash.h"

#define PIECE	((uint64_t)1 << 20)	/* most bytes in one read */
#define ALIGN	4096u			/* O_DIRECT: buffers, offsets and lengths */
#define CUT	AR_CUT			/* files are only cut at multiples of this: whole BLAKE3 chunks */

typedef struct {
	uint64_t ino, size;
	size_t name;		/* offset in g_names */
	int64_t mtime_ns;
	uint32_t mode, uid, gid;
	enum { NOT_A_FILE, UNREADABLE, OPENED } state;
} file_t;

typedef struct {
	uint64_t phys;		/* disk address: only ever used to sort */
	uint64_t foff;		/* where in the file: a multiple of CUT */
	uint32_t len;		/* ends at a multiple of CUT, or at the end of the file */
	uint32_t file;
	uint32_t block, boff;	/* where in the stream: which block, and where in it */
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
static size_t g_nblocks;
static uint32_t *g_len;			/* bytes in each block: at most g_block */
static atomic_uint g_errors, g_nomap;

/* ---- failure: a half-written stream is no use, so remove it ---- */

static const char *g_out;
static char **g_parts;			/* names of the output files made so far */
static atomic_size_t g_nparts;
static const char *_Atomic g_side[2];	/* the -M and -H files, once made */

static void remove_parts(void)		/* also called from a signal handler */
{
	for (int i = 0; i < 2; i++)
		if (g_side[i])
			unlink(g_side[i]);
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
		uint64_t n = PIECE - from % PIECE;	/* cut where BLAKE3's tree does */
		if (n > to - from)
			n = to - from;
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
			p -= a % CUT;
			a -= a % CUT;
			b = b < size ? b - b % CUT : size;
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
			f->state = errno == ELOOP ? NOT_A_FILE : UNREADABLE;	/* ELOOP: a symlink */
			if (f->state == UNREADABLE)
				complain(g_names + f->name, strerror(errno));
		} else if (S_ISREG(st.st_mode)) {
			f->state = OPENED;
			f->size = (uint64_t)st.st_size;
			f->mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec;
			f->mode = st.st_mode & 07777;
			f->uid = st.st_uid;
			f->gid = st.st_gid;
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

	/* Pack the pieces into blocks. A block that cannot be filled at a CUT ends short. */
	for (size_t i = 0; i < n; i++)
		g_total += all[i].len;
	size_t cap = n + g_total / (g_block / 2) + 1, capb = 0;
	g_pc = xrealloc(NULL, cap * sizeof *g_pc);
	size_t fill = g_block;	/* of the last block; none yet */
	for (size_t i = 0; i < n; i++) {
		piece_t p = all[i];
		while (p.len) {
			uint64_t room = g_block - fill;
			piece_t q = p;
			if (q.len > room)
				q.len = (uint32_t)((p.foff + room) / CUT * CUT > p.foff ? (p.foff + room) / CUT * CUT - p.foff : 0);
			if (!q.len) {
				if (g_nblocks == capb)
					g_len = xrealloc(g_len, (capb = capb ? capb * 2 : 1024) * sizeof *g_len);
				g_len[g_nblocks++] = 0;
				fill = 0;
				continue;
			}
			q.block = (uint32_t)(g_nblocks - 1);
			q.boff = (uint32_t)fill;
			if (g_npc == cap)
				g_pc = xrealloc(g_pc, (cap *= 2) * sizeof *g_pc);
			g_pc[g_npc++] = q;
			fill += q.len;
			g_len[g_nblocks - 1] = (uint32_t)fill;
			p.foff += q.len;
			p.len -= q.len;
		}
	}
	free(all);
}

/* ---- BLAKE3, one digest per file ---- */

static int g_hash;
static fh_file *g_hashes;		/* one per file, as g_files */
static atomic_ullong g_hashns;

static void hash_plan(void)
{
	if (!(g_hashes = calloc(g_nfiles + 1, sizeof *g_hashes)))
		die("out of memory");
	for (size_t i = 0; i < g_npc; i++)
		fh_expect(&g_hashes[g_pc[i].file], g_files[g_pc[i].file].size, g_pc[i].foff, g_pc[i].len);
	if (fh_ready(g_hashes, g_nfiles))
		die("out of memory");
}

/* ---- the ring: block b lives in slot b % g_slots until it is written ---- */

static uint8_t *g_buf;
static size_t g_slots;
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

static atomic_size_t g_nextpiece;

static void *reader(void *arg)
{
	(void)arg;
	int fd = -1;
	uint32_t cur = UINT32_MAX;
	for (size_t i; (i = atomic_fetch_add(&g_nextpiece, 1)) < g_npc;) {
		const piece_t *p = &g_pc[i];
		const file_t *f = &g_files[p->file];
		size_t b = p->block, slot = b % g_slots;
		if (b >= atomic_load(&g_written) + g_slots) {
			uint64_t t0 = now_ns();
			pthread_mutex_lock(&g_mu);
			while (b >= atomic_load(&g_written) + g_slots)
				pthread_cond_wait(&g_freed, &g_mu);
			pthread_mutex_unlock(&g_mu);
			atomic_fetch_add(&g_readwait, now_ns() - t0);
		}
		uint8_t *dst = g_buf + slot * g_block + p->boff;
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
			if (g_hash)
				fh_lost(&g_hashes[p->file], p->len);
		} else if (g_hash) {	/* from where it lies in the stream: exactly what will be written */
			uint64_t t0 = now_ns();
			fh_piece(&g_hashes[p->file], p->foff, p->len, dst);
			atomic_fetch_add(&g_hashns, now_ns() - t0);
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
		size_t n = ZSTD_compress2(z, g_frames + slot * g_framecap, g_framecap, g_buf + slot * g_block, g_len[b]);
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
		atomic_store(&g_left[b % g_slots], g_len[b + g_slots]);
	pthread_mutex_lock(&g_mu);
	atomic_store(&g_written, b + 1);
	pthread_cond_broadcast(&g_freed);
	pthread_cond_broadcast(&g_filled);	/* a compressor may be waiting for the block that now has this slot */
	pthread_mutex_unlock(&g_mu);
}

/* O_DIRECT needs whole ALIGNs: pad p, which has room; part_close cuts it off. */
static void write_padded(int fd, uint8_t *p, size_t n, uint64_t off)
{
	size_t pad = (ALIGN - n % ALIGN) % ALIGN;
	memset(p + n, 0, pad);
	write_full(fd, p, n + pad, off);
}

/* Wait for block b, or with -z its frame. */
static const uint8_t *next_block(size_t b, size_t *n)
{
	size_t slot = b % g_slots;
	pthread_cond_t *c = g_level ? &g_packed : &g_filled;
#define READY (g_level ? atomic_load(&g_frameof[slot]) == b + 1 : block_full(b))
	if (!READY) {
		uint64_t t0 = now_ns();
		pthread_mutex_lock(&g_mu);
		while (!READY)
			pthread_cond_wait(c, &g_mu);
		pthread_mutex_unlock(&g_mu);
		g_writewait += now_ns() - t0;
	}
#undef READY
	*n = g_level ? g_framelen[slot] : g_len[b];
	return g_level ? g_frames + slot * g_framecap : g_buf + slot * g_block;
}

/* ---- the index ---- */

static int g_index;
static ar_block *g_blocks;		/* filled in as they are written */
static size_t g_indexlen;		/* known once the plan is made */
static uint64_t g_indexns;

static int by_name(const void *a, const void *b)
{
	return strcmp(g_names + g_files[*(const uint32_t *)a].name, g_names + g_files[*(const uint32_t *)b].name);
}

/* The files, by name; *n of them. */
static uint32_t *sorted_files(size_t *n)
{
	uint32_t *ix = xrealloc(NULL, g_nfiles * sizeof *ix);
	*n = 0;
	for (size_t i = 0; i < g_nfiles; i++)
		if (g_files[i].state != NOT_A_FILE)
			ix[(*n)++] = (uint32_t)i;
	qsort(ix, *n, sizeof *ix, by_name);
	return ix;
}

static void index_plan(void)
{
	g_indexlen = sizeof(ar_head) + g_npc * sizeof(ar_piece) + g_nblocks * sizeof(ar_block);
	for (size_t i = 0; i < g_nfiles; i++)
		if (g_files[i].state != NOT_A_FILE)
			g_indexlen += sizeof(ar_file) + strlen(g_names + g_files[i].name);
	g_blocks = xrealloc(NULL, g_nblocks * sizeof *g_blocks);
}

#define FOFF(x) ((x).foff)
RADIX_DEFINE(sort_by_foff, piece_t, FOFF)
#define FILENO(x) ((uint64_t)(x).file)
RADIX_DEFINE(sort_by_file, piece_t, FILENO)

/* Once every block is written, and so every piece hashed. */
static uint8_t *index_make(void)
{
	size_t nf, names = 0;
	uint32_t *ix = sorted_files(&nf);
	piece_t *pc = xrealloc(NULL, g_npc * sizeof *pc), *tmp = xrealloc(NULL, g_npc * sizeof *tmp);
	if (g_npc)
		memcpy(pc, g_pc, g_npc * sizeof *pc);
	sort_by_foff(pc, g_npc, tmp);		/* stable, so: by file, then by place in it */
	sort_by_file(pc, g_npc, tmp);
	free(tmp);
	size_t *first = xrealloc(NULL, (g_nfiles + 1) * sizeof *first), k = 0;
	for (size_t i = 0; i <= g_nfiles; i++) {
		while (k < g_npc && pc[k].file < i)
			k++;
		first[i] = k;
	}

	uint8_t *buf = xrealloc(NULL, g_indexlen);
	ar_head *h = (ar_head *)buf;
	ar_file *f = (ar_file *)(h + 1);
	ar_piece *p = (ar_piece *)(f + nf);
	ar_block *b = (ar_block *)(p + g_npc);
	char *name = (char *)(b + g_nblocks), *name0 = name;
	for (size_t i = 0; i < nf; i++, f++) {
		const file_t *g = &g_files[ix[i]];
		const fh_file *d = &g_hashes[ix[i]];
		size_t len = strlen(g_names + g->name), a = first[ix[i]], z = first[ix[i] + 1];
		*f = (ar_file){ .size = g->size, .mtime_ns = g->mtime_ns, .npieces = (uint32_t)(z - a), .name_len = (uint32_t)len,
				.mode = g->mode, .uid = g->uid, .gid = g->gid };
		if (g->state == UNREADABLE || atomic_load(&d->bad))
			f->flags = AR_INCOMPLETE;
		else
			memcpy(f->digest, d->digest, B3_OUT);
		for (; a < z; a++)
			*p++ = (ar_piece){ pc[a].block, pc[a].boff, pc[a].len };
		memcpy(name, g_names + g->name, len);
		name += len;
		names += len;
	}
	if (g_nblocks)
		memcpy(b, g_blocks, g_nblocks * sizeof *b);
	*h = (ar_head){ .version = AR_VERSION, .codec = g_level != 0, .nfiles = nf, .npieces = g_npc,
			.nblocks = g_nblocks, .names_len = names, .skipped = g_skipped + (g_nfiles - nf) };
	memcpy(h->magic, AR_HEAD_MAGIC, sizeof h->magic);
	if (name0 + names != (char *)buf + g_indexlen) {
		errno = 0;
		die("bug: index is not the size planned");
	}
	free(first);
	free(pc);
	free(ix);
	return buf;
}

/*
 * Blocks and frames have any length, so they are gathered into full buffers for
 * writing. A part ends between them: with -z, each is a valid .zst by itself.
 */
static struct {
	uint8_t *w;
	size_t fill, part;
	uint64_t off;		/* in this part, of w[0] */
	int fd, numbered;
} g_o = { .fd = -1 };

static void out_end(void)
{
	if (g_o.fd < 0)
		return;
	write_padded(g_o.fd, g_o.w, g_o.fill, g_o.off);
	part_close(g_o.fd, g_o.part, g_o.off + g_o.fill);
	g_o.fd = -1;
}

/* The next n bytes belong together: start a new part if they do not fit in this one. */
static void out_begin(size_t n, uint64_t want)
{
	if (g_discard)
		return;
	if (g_o.fd >= 0 && g_o.off + g_o.fill + n > g_split) {
		out_end();
		g_o.part++;
	}
	if (g_o.fd < 0) {
		g_o.fd = part_open(g_o.part, g_o.numbered, want < g_split ? want : g_split);
		g_o.off = g_o.fill = 0;
	}
}

static void out_put(const void *data, size_t n)
{
	const uint8_t *p = data;
	if (g_discard) {
		g_o.off += n;
		g_written_bytes += n;
		return;
	}
	while (n) {
		size_t m = n < g_block - g_o.fill ? n : g_block - g_o.fill;
		memcpy(g_o.w + g_o.fill, p, m);
		p += m;
		n -= m;
		if ((g_o.fill += m) == g_block) {
			write_full(g_o.fd, g_o.w, g_block, g_o.off);
			g_o.off += g_block;
			g_o.fill = 0;
		}
	}
}

#define INDEX_EXTRA	(2 * sizeof(uint32_t) + sizeof(ar_trailer))	/* at most, around the index */

static void write_index(void)
{
	uint64_t t0 = now_ns();
	uint8_t *ix = index_make();
	uint32_t skip[2] = { AR_SKIPPABLE, (uint32_t)(g_indexlen + sizeof(ar_trailer)) };
	out_begin(g_indexlen + INDEX_EXTRA, g_indexlen + INDEX_EXTRA);
	if (g_level)
		out_put(skip, sizeof skip);
	ar_trailer t = { .version = AR_VERSION, .parts = (uint32_t)g_o.part + 1,
			 .index_off = g_o.off + g_o.fill, .index_len = g_indexlen };
	memcpy(t.magic, AR_TRAILER_MAGIC, sizeof t.magic);
	b3_hash(ix, g_indexlen, t.index_digest);
	b3_hash((const uint8_t *)&t, offsetof(ar_trailer, self), t.self);
	g_indexns = now_ns() - t0;
	out_put(ix, g_indexlen);
	out_put(&t, sizeof t);
	free(ix);
}

static void write_all(void)
{
	/* If the most it can come to fits in one part, call that OUT; else number them. */
	g_o.numbered = (g_level ? (uint64_t)g_nblocks * g_framecap : g_total) + (g_index ? g_indexlen + INDEX_EXTRA : 0) > g_split;
	if (posix_memalign((void **)&g_o.w, ALIGN, g_block))
		die("out of memory");
	uint64_t todo = g_total + (g_index ? g_indexlen + INDEX_EXTRA : 0);
	for (size_t b = 0; b < g_nblocks; b++) {
		size_t n;
		const uint8_t *p = next_block(b, &n);
		out_begin(n, todo);
		out_put(p, n);
		if (g_index)
			g_blocks[b] = (ar_block){ (uint32_t)g_o.part, (uint32_t)n, g_len[b] };
		todo -= g_len[b];
		release(b);
	}
	if (g_index)
		write_index();
	else if (!g_nblocks)
		out_begin(0, 0);		/* nothing to write, but OUT is still made */
	if (!g_discard)
		out_end();
	free(g_o.w);
	/* It did fit in one part after all. A signal now finds a complete OUT, and leaves it. */
	if (g_o.numbered && atomic_load(&g_nparts) == 1 && renameat2(AT_FDCWD, g_parts[0], AT_FDCWD, g_out, RENAME_NOREPLACE))
		fprintf(stderr, "dirstream: %s keeps its number: %s\n", g_parts[0], strerror(errno));
}

static void *writer(void *arg)
{
	(void)arg;
	if (!g_discard)
		g_parts = xrealloc(NULL, (g_nblocks + 1) * sizeof *g_parts);
	write_all();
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
		atomic_init(&g_left[i], i < g_nblocks ? g_len[i] : 0);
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

/* Refuses to overwrite, except that /dev/null will do. */
static FILE *side_open(int which, const char *path)
{
	int null = !strcmp(path, "/dev/null");
	FILE *o = fopen(path, null ? "we" : "wxe");
	if (!o)
		die("%s", path);
	if (!null)
		g_side[which] = path;
	return o;
}

static void write_map(const char *path)
{
	FILE *o = side_open(0, path);
	uint64_t start = 0;	/* of the block, in the stream */
	fputs("# stream_offset\tfile_offset\tlength\tinode\tname (\\xHH: control characters and backslash)\n", o);
	for (size_t i = 0; i < g_npc; i++) {
		const piece_t *p = &g_pc[i];
		const file_t *f = &g_files[p->file];
		if (i && p->block != p[-1].block)
			start += g_len[p[-1].block];
		fprintf(o, "%" PRIu64 "\t%" PRIu64 "\t%" PRIu32 "\t%" PRIu64 "\t", start + p->boff, p->foff, p->len, f->ino);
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

static void write_hashes(FILE *o, const char *path)
{
	size_t n;
	uint32_t *ix = sorted_files(&n);
	for (size_t i = 0; i < n; i++)
		if (g_files[ix[i]].state == OPENED && !atomic_load(&g_hashes[ix[i]].bad))
			ar_print_digest(o, g_hashes[ix[i]].digest, g_names + g_files[ix[i]].name);
	free(ix);
	if (fflush(o) || (fsync(fileno(o)) && errno != EINVAL) || fclose(o))
		die("%s", path);
}

static int usage(void)
{
	fputs("usage: dirstream [options] DIR OUT      (OUT /dev/null: do everything but write)\n"
	      "  -i        add an index, so that unstream can restore the files; hashes them too\n"
	      "  -z N      compress with zstd at level N, 1 to 19; try 1 first\n"
	      "  -c N      compressor threads (one per physical core)\n"
	      "  -t N      reads in flight, one thread each (32)\n"
	      "  -b SIZE   block: what one write holds (4M)\n"
	      "  -m SIZE   memory for the ring of blocks (128M; 256M with -z)\n"
	      "  -s SIZE   split the output into files of at most SIZE (just under 4G)\n"
	      "  -B        write through the page cache, not with O_DIRECT\n"
	      "  -H FILE   also hash every file with BLAKE3; FILE is for b3sum --check, in DIR\n"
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
	const char *map = NULL, *hashes = NULL;
	int compress = 0, ncomp = 0;
	for (int c; (c = getopt(argc, argv, "iz:c:t:b:m:s:BH:M:")) != -1;)
		switch (c) {
		case 'i': g_index = 1; break;
		case 'z': g_level = atoi(optarg); compress = 1; break;
		case 'c': g_ncomp = (unsigned)atoi(optarg); ncomp = 1; break;
		case 't': g_readers = (unsigned)atoi(optarg); break;
		case 'b': g_block = size_arg(optarg); break;
		case 'm': g_ring = size_arg(optarg); break;
		case 's': g_split = size_arg(optarg); break;
		case 'B': g_direct = 0; break;
		case 'H': hashes = optarg; break;
		case 'M': map = optarg; break;
		default: return usage();
		}
	if (argc - optind != 2)
		return usage();
	if (!g_split)	/* just under 4 GiB, FAT32's limit */
		g_split = ((uint64_t)4 << 30) - ((uint64_t)4 << 20);
	errno = 0;
	if (g_readers < 1 || g_readers > 1024)
		die("-t must be 1 to 1024");
	if (g_block % ALIGN || g_block % CUT || g_block > (1u << 30))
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
	if (g_split < (compress ? 2 : 1) * (uint64_t)g_block)
		die(compress ? "-s must be at least two blocks with -z" : "-s must be at least one block");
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
	if ((g_hash = hashes || g_index))
		hash_plan();
	if (g_index) {
		index_plan();
		errno = 0;
		if (g_indexlen + INDEX_EXTRA > (g_split < UINT32_MAX ? g_split : UINT32_MAX))
			die("the index takes %zu bytes and must fit in one part: use a larger -s", g_indexlen);
	}
	uint64_t t1 = now_ns();
	if (!g_discard) {
		char *s = strdup(g_out), *slash = s ? strrchr(s, '/') : NULL;
		struct statvfs v;
		if (slash)
			slash[slash == s] = 0;
		if (s && statvfs(slash ? s : ".", &v))
			die("%s", slash ? s : ".");
		errno = 0;
		if (s && !g_level && (uint64_t)v.f_bavail * v.f_frsize < g_total + g_indexlen)	/* compressed: only trying will tell */
			die("needs %" PRIu64 " MiB, but the destination has %" PRIu64 " MiB free",
			    (g_total + g_indexlen) >> 20, ((uint64_t)v.f_bavail * v.f_frsize) >> 20);
		free(s);
	}
	struct sigaction sa = { .sa_handler = on_signal };
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	if (map)
		write_map(map);
	FILE *ho = hashes ? side_open(1, hashes) : NULL;	/* now, not after a long copy, if it cannot be */
	uint64_t t2 = now_ns();
	copy();
	if (ho)
		write_hashes(ho, hashes);
	if (!g_discard) {
		uint64_t t = now_ns();
		sync_outdir();
		g_syncns += now_ns() - t;
	}
	uint64_t t3 = now_ns();

	size_t nf = 0;
	for (size_t i = 0; i < g_nfiles; i++)
		nf += g_files[i].state == OPENED;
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
	if (g_index)
		printf("index   %.1f MiB, made in %.3f s\n", (double)g_indexlen / 1048576, (double)g_indexns / 1e9);
	if (g_hash)
		printf("hash    BLAKE3, %.2f s of CPU, %.1f GiB/s a thread\n", (double)atomic_load(&g_hashns) / 1e9,
		       g_hashns ? (double)g_total / 1.073741824 / (double)atomic_load(&g_hashns) : 0);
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
