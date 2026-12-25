/*
 * unstream — list, test or restore an archive made by dirstream -i.
 *
 *   unstream [-t N] ARCHIVE DIR [NAME...]    restore all the files, or those named
 *   unstream -T [-t N] ARCHIVE [NAME...]     read and check them, write nothing
 *   unstream -l ARCHIVE                      list; reads only the index
 *   unstream -H ARCHIVE                      list the digests, for b3sum --check
 *
 * ARCHIVE is the name given to dirstream: if it is not there, ARCHIVE.001 and
 * so on are looked for. DIR is made if need be, and must be empty.
 *
 * Only the blocks that hold wanted files are read, in the order they lie in the
 * archive, by several threads. Each decodes its block, writes every piece where
 * it belongs and hashes it. A file whose digest is wrong is named and removed.
 *
 * The archive is not trusted: every number in it is checked before it is used,
 * and a digest shows damage, not forgery.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

#include "archive.h"
#include "filehash.h"

typedef struct { uint64_t foff; uint32_t block, boff, len, file; } job_t;	/* one piece of a wanted file */

static const char *g_ar;
static int *g_part;			/* the parts, open */
static uint64_t *g_partlen;
static size_t g_nparts;

static ar_head *g_h;
static const ar_file *g_f;
static const ar_piece *g_p;
static const ar_block *g_b;
static char **g_name;			/* per file, terminated */
static size_t *g_piece0;		/* per file: its first piece */
static uint64_t *g_boff;		/* per block: where it starts in its part */

static uint8_t *g_want;			/* per file */
static fh_file *g_hash;
static job_t *g_jobs;			/* by block */
static size_t g_njobs, *g_todo, g_ntodo;	/* where each wanted block's jobs start */
static atomic_size_t g_next, g_nextempty;
static atomic_int *g_sparse;		/* per file: some piece was all zeros, and was not written */

static int g_out = -1;			/* DIR, or -1 to write nothing */
static atomic_uint g_bad;
static atomic_ullong g_bytes, g_readbytes;
static atomic_size_t g_good;

static _Noreturn void die(const char *fmt, ...)
{
	int e = errno;
	va_list ap;
	va_start(ap, fmt);
	fputs("unstream: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	if (e)
		fprintf(stderr, ": %s", strerror(e));
	fputc('\n', stderr);
	_exit(2);
}

/* The archive itself is wrong: nothing the system reported. */
#define BROKEN(...) do { errno = 0; die(__VA_ARGS__); } while (0)

static void complain(const char *name, const char *what)
{
	atomic_fetch_add(&g_bad, 1);
	fprintf(stderr, "unstream: %s: %s\n", name, what);
}

static void *xcalloc(size_t n, size_t size)
{
	void *p = calloc(n ? n : 1, size);
	if (!p)
		die("out of memory");
	return p;
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* 0, or -1 with errno 0 if the file ends first. */
static int pread_full(int fd, void *buf, size_t n, uint64_t off)
{
	for (uint8_t *p = buf; n;) {
		ssize_t r = pread(fd, p, n, (off_t)off);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			if (!r)
				errno = 0;
			return -1;
		}
		p += r;
		off += (uint64_t)r;
		n -= (size_t)r;
	}
	return 0;
}

/* ---- the archive ---- */

static int part_add(const char *name)
{
	struct stat st;
	int fd = open(name, O_RDONLY | O_CLOEXEC);
	if (fd < 0 && errno == ENOENT)
		return 0;
	if (fd < 0 || fstat(fd, &st))
		die("%s", name);
	if (!S_ISREG(st.st_mode))
		BROKEN("%s: not a regular file", name);
	g_part = realloc(g_part, (g_nparts + 1) * sizeof *g_part);
	g_partlen = realloc(g_partlen, (g_nparts + 1) * sizeof *g_partlen);
	if (!g_part || !g_partlen)
		die("out of memory");
	g_part[g_nparts] = fd;
	g_partlen[g_nparts++] = (uint64_t)st.st_size;
	return 1;
}

static void open_parts(void)
{
	if (part_add(g_ar))
		return;
	for (;;) {
		char *name;
		if (asprintf(&name, "%s.%03zu", g_ar, g_nparts + 1) < 0)
			die("out of memory");
		int more = part_add(name);
		free(name);
		if (!more)
			break;
	}
	errno = ENOENT;
	if (!g_nparts)
		die("%s", g_ar);
}

static int digest_ok(const void *data, size_t n, const uint8_t want[B3_OUT])
{
	uint8_t d[B3_OUT];
	b3_hash(data, n, d);
	return !memcmp(d, want, B3_OUT);
}

/*
 * Read the index and check all of it. After this, every piece lies inside its
 * block and its file, every file is covered exactly, every block lies inside
 * its part, and every name is a plain name.
 */
static void read_index(void)
{
	ar_trailer t;
	const size_t last = g_nparts - 1;
	const uint64_t size = g_partlen[last];
	const char *hint = "the last part may be missing or cut short, or it was made without -i";
	if (size < sizeof t || pread_full(g_part[last], &t, sizeof t, size - sizeof t) || memcmp(t.magic, AR_TRAILER_MAGIC, sizeof t.magic))
		BROKEN("%s: no index at the end: %s", g_ar, hint);
	if (!digest_ok(&t, offsetof(ar_trailer, self), t.self))
		BROKEN("%s: the trailer is damaged", g_ar);
	if (t.version != AR_VERSION)
		BROKEN("%s: format version %u; this reads only %u", g_ar, t.version, AR_VERSION);
	if (t.parts != g_nparts)
		BROKEN("%s: made in %u parts, but %zu are here", g_ar, t.parts, g_nparts);
	if (t.index_len > size - sizeof t || t.index_off != size - sizeof t - t.index_len || t.index_len < sizeof *g_h)
		BROKEN("%s: the trailer does not fit the file", g_ar);
	uint8_t *ix = malloc(t.index_len);
	if (!ix)
		die("an index of %" PRIu64 " bytes", t.index_len);
	if (pread_full(g_part[last], ix, t.index_len, t.index_off))
		die("%s: reading the index", g_ar);
	if (!digest_ok(ix, t.index_len, t.index_digest))
		BROKEN("%s: the index is damaged", g_ar);

	g_h = (ar_head *)ix;
	const uint64_t n = t.index_len;
	if (memcmp(g_h->magic, AR_HEAD_MAGIC, sizeof g_h->magic) || g_h->version != AR_VERSION || g_h->codec > 1)
		BROKEN("%s: not an index this can read", g_ar);
	if (g_h->nfiles > n || g_h->npieces > n || g_h->nblocks > n || g_h->names_len > n ||	/* so the sum cannot wrap */
	    n != sizeof *g_h + g_h->nfiles * sizeof *g_f + g_h->npieces * sizeof *g_p + g_h->nblocks * sizeof *g_b + g_h->names_len)
		BROKEN("%s: the index does not add up", g_ar);
	if (g_h->nfiles > UINT32_MAX)
		BROKEN("%s: too many files", g_ar);
	g_f = (const ar_file *)(g_h + 1);
	g_p = (const ar_piece *)(g_f + g_h->nfiles);
	g_b = (const ar_block *)(g_p + g_h->npieces);
	const char *names = (const char *)(g_b + g_h->nblocks);

	g_boff = xcalloc(g_h->nblocks, sizeof *g_boff);
	uint64_t off = 0;
	for (size_t b = 0; b < g_h->nblocks; b++) {
		const ar_block *k = &g_b[b];
		if (b && k->part != k[-1].part)
			off = 0;
		if (k->part > last || (b && k->part < k[-1].part) || !k->raw || k->raw > AR_MAXBLOCK ||
		    k->stored > ZSTD_compressBound(AR_MAXBLOCK) || (!g_h->codec && k->stored != k->raw) ||
		    off + k->stored > (k->part == last ? t.index_off : g_partlen[k->part]))
			BROKEN("%s: block %zu is out of place", g_ar, b);
		g_boff[b] = off;
		off += k->stored;
	}

	g_name = xcalloc(g_h->nfiles, sizeof *g_name);
	g_piece0 = xcalloc(g_h->nfiles, sizeof *g_piece0);
	char *copy = xcalloc(g_h->names_len + g_h->nfiles, 1);
	uint64_t at = 0, pc = 0;
	for (size_t i = 0; i < g_h->nfiles; i++) {
		const ar_file *f = &g_f[i];
		if (!f->name_len || f->name_len > g_h->names_len - at || f->npieces > g_h->npieces - pc)
			BROKEN("%s: file %zu does not fit the index", g_ar, i);
		g_name[i] = memcpy(copy, names + at, f->name_len);
		copy += f->name_len + 1;
		at += f->name_len;
		if (strlen(g_name[i]) != f->name_len || strchr(g_name[i], '/') || !strcmp(g_name[i], ".") || !strcmp(g_name[i], ".."))
			BROKEN("%s: file %zu has a forbidden name", g_ar, i);
		if (i && strcmp(g_name[i - 1], g_name[i]) >= 0)
			BROKEN("%s: file %zu is out of order", g_ar, i);
		if (f->mode & ~07777u || f->flags & ~AR_INCOMPLETE)
			BROKEN("%s: file %zu has unknown bits set", g_ar, i);
		g_piece0[i] = pc;
		uint64_t pos = 0;
		for (uint32_t k = 0; k < f->npieces; k++, pc++) {
			const ar_piece *p = &g_p[pc];
			if (p->block >= g_h->nblocks || !p->len || p->boff > g_b[p->block].raw || p->len > g_b[p->block].raw - p->boff ||
			    pos % AR_CUT || p->len > f->size - pos)
				BROKEN("%s: file %zu has a piece out of place", g_ar, i);
			pos += p->len;
		}
		if (pos != f->size)
			BROKEN("%s: file %zu is not all there", g_ar, i);
	}
	if (at != g_h->names_len || pc != g_h->npieces)
		BROKEN("%s: the index has parts that belong to no file", g_ar);
}

/* ---- restore ---- */

static int open_out(uint32_t file)
{
	int fd = openat(g_out, g_name[file], O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		die("%s", g_name[file]);
	return fd;
}

/* Its last piece is in, and its digest is known. fd: the file, or -1 if there is none. */
static void finish(uint32_t file, int fd)
{
	const ar_file *f = &g_f[file];
	const int lost = atomic_load(&g_hash[file].bad), wrong = !lost && memcmp(g_hash[file].digest, f->digest, B3_OUT);
	if (lost || wrong) {
		complain(g_name[file], lost ? "part of it could not be read" : "contents do not match the digest");
		if (g_out >= 0 && unlinkat(g_out, g_name[file], 0) && errno != ENOENT)
			die("%s: removing it", g_name[file]);
		return;
	}
	atomic_fetch_add(&g_good, 1);
	atomic_fetch_add(&g_bytes, f->size);
	if (g_out < 0)
		return;
	uint32_t mode = f->mode;
	if (atomic_load(&g_sparse[file]) && ftruncate(fd, (off_t)f->size))
		die("%s", g_name[file]);
	if (!geteuid()) {
		if (fchown(fd, f->uid, f->gid))
			die("%s: setting its owner", g_name[file]);
	} else if (f->uid != geteuid() || f->gid != getegid()) {
		mode &= ~06000u;		/* set-id bits were meant for another owner */
	}
	int64_t s = f->mtime_ns / 1000000000, ns = f->mtime_ns % 1000000000;
	if (ns < 0) {
		ns += 1000000000;
		s--;
	}
	const struct timespec ts[2] = { { .tv_nsec = UTIME_OMIT }, { .tv_sec = s, .tv_nsec = ns } };
	if (fchmod(fd, mode) || futimens(fd, ts))
		die("%s: setting its mode and time", g_name[file]);
}

static void write_piece(int fd, const job_t *j, const uint8_t *data)
{
	for (size_t done = 0; done < j->len;) {
		ssize_t r = pwrite(fd, data + done, j->len - done, (off_t)(j->foff + done));
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			die("%s: writing", g_name[j->file]);
		done += (size_t)r;
	}
	/*
	 * Have the disk start on it now, while the archive is still being read.
	 * Left alone, the kernel keeps much of it in memory until the syncfs at the
	 * end, which then took nearly as long as all the reading. Only a hint: it
	 * makes nothing durable, and syncfs reports any error, so ignore them here.
	 */
	(void)sync_file_range(fd, (off_t)j->foff, j->len, SYNC_FILE_RANGE_WRITE);
}

static void put_piece(const job_t *j, const uint8_t *data)
{
	int fd = -1;
	if (g_out >= 0) {
		fd = open_out(j->file);
		if (j->len >= AR_CUT && !data[0] && !memcmp(data, data + 1, j->len - 1))
			atomic_store(&g_sparse[j->file], 1);	/* all zeros: leave a hole */
		else
			write_piece(fd, j, data);
	}
	if (fh_piece(&g_hash[j->file], j->foff, j->len, data))
		finish(j->file, fd);
	if (fd >= 0 && close(fd))
		die("%s", g_name[j->file]);
}

static void grow(uint8_t **p, size_t *cap, size_t n)
{
	if (n <= *cap)
		return;
	free(*p);
	if (!(*p = malloc(*cap = n)))
		die("out of memory");
}

static void *worker(void *arg)
{
	(void)arg;
	uint8_t *in = NULL, *raw = NULL;
	size_t incap = 0, rawcap = 0;
	ZSTD_DCtx *z = g_h->codec ? ZSTD_createDCtx() : NULL;
	if (g_h->codec && !z)
		die("out of memory");
	for (size_t i; (i = atomic_fetch_add(&g_nextempty, 1)) < g_h->nfiles;)	/* no block will bring these */
		if (g_want[i] && !g_f[i].size && !(g_f[i].flags & AR_INCOMPLETE)) {
			int fd = g_out >= 0 ? open_out((uint32_t)i) : -1;
			finish((uint32_t)i, fd);
			if (fd >= 0 && close(fd))
				die("%s", g_name[i]);
		}
	for (size_t k; (k = atomic_fetch_add(&g_next, 1)) < g_ntodo;) {
		const job_t *j = &g_jobs[g_todo[k]], *end = &g_jobs[g_todo[k + 1]];
		const ar_block *b = &g_b[j->block];
		const uint8_t *data = NULL;
		grow(&in, &incap, b->stored);
		int ok = !pread_full(g_part[b->part], in, b->stored, g_boff[j->block]);
		if (!ok)
			fprintf(stderr, "unstream: %s: block %u: %s\n", g_ar, j->block, errno ? strerror(errno) : "cut short");
		atomic_fetch_add(&g_readbytes, b->stored);
		if (ok && z) {
			grow(&raw, &rawcap, b->raw);
			size_t n = ZSTD_decompressDCtx(z, raw, b->raw, in, b->stored);
			data = raw;
			if (ZSTD_isError(n) || n != b->raw) {
				ok = 0;
				fprintf(stderr, "unstream: %s: block %u: %s\n", g_ar, j->block, ZSTD_isError(n) ? ZSTD_getErrorName(n) : "wrong length");
			}
		} else {
			data = in;
		}
		for (; j < end; j++)
			if (ok)
				put_piece(j, data + j->boff);
			else if (fh_lost(&g_hash[j->file], j->len))
				finish(j->file, -1);
	}
	ZSTD_freeDCtx(z);
	free(in);
	free(raw);
	return NULL;
}

#define BLOCK(x) ((uint64_t)(x).block)
RADIX_DEFINE(sort_jobs, job_t, BLOCK)

static void plan(void)
{
	g_hash = xcalloc(g_h->nfiles + 1, sizeof *g_hash);
	g_sparse = xcalloc(g_h->nfiles, sizeof *g_sparse);
	g_jobs = xcalloc(g_h->npieces, sizeof *g_jobs);
	for (size_t i = 0; i < g_h->nfiles; i++) {
		if (!g_want[i])
			continue;
		if (g_f[i].flags & AR_INCOMPLETE) {
			complain(g_name[i], "was not read in full when the archive was made, so there is nothing sound to restore");
			continue;
		}
		uint64_t pos = 0;
		g_hash[i].size = g_f[i].size;
		for (size_t k = g_piece0[i]; k < g_piece0[i] + g_f[i].npieces; k++) {
			g_jobs[g_njobs++] = (job_t){ pos, g_p[k].block, g_p[k].boff, g_p[k].len, (uint32_t)i };
			fh_expect(&g_hash[i], g_f[i].size, pos, g_p[k].len);
			pos += g_p[k].len;
		}
	}
	if (fh_ready(g_hash, g_h->nfiles))
		die("out of memory");
	job_t *tmp = xcalloc(g_njobs, sizeof *tmp);
	sort_jobs(g_jobs, g_njobs, tmp);
	free(tmp);
	g_todo = xcalloc(g_njobs + 1, sizeof *g_todo);
	for (size_t i = 0; i < g_njobs; i++)
		if (!i || g_jobs[i].block != g_jobs[i - 1].block)
			g_todo[g_ntodo++] = i;
	g_todo[g_ntodo] = g_njobs;
}

static void open_outdir(const char *dir)
{
	if (mkdir(dir, 0777) && errno != EEXIST)
		die("%s", dir);
	if ((g_out = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
		die("%s", dir);
	int fd = dup(g_out);
	DIR *d = fd < 0 ? NULL : fdopendir(fd);
	if (!d)
		die("%s", dir);
	for (struct dirent *e; (e = readdir(d));)
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, ".."))
			BROKEN("%s: not empty", dir);
	closedir(d);
}

/* ---- main ---- */

static void list(void)
{
	for (size_t i = 0; i < g_h->nfiles; i++) {
		const ar_file *f = &g_f[i];
		time_t s = (time_t)(f->mtime_ns / 1000000000 - (f->mtime_ns % 1000000000 < 0));
		struct tm tm;
		char when[32] = "?";
		if (localtime_r(&s, &tm))
			strftime(when, sizeof when, "%F %T", &tm);
		printf("%04o %5u %5u %12" PRIu64 " %s ", f->mode, f->uid, f->gid, f->size, when);
		for (const unsigned char *c = (const unsigned char *)g_name[i]; *c; c++)
			if (*c < 0x20 || *c == '\\' || *c == 0x7f)
				printf("\\x%02x", *c);
			else
				putchar(*c);
		puts(f->flags & AR_INCOMPLETE ? "   [not read in full]" : "");
	}
}

static int usage(void)
{
	fputs("usage: unstream [-t N] ARCHIVE DIR [NAME...]   restore all files, or those named\n"
	      "       unstream -T [-t N] ARCHIVE [NAME...]    check them, write nothing\n"
	      "       unstream -l ARCHIVE                     list the files\n"
	      "       unstream -H ARCHIVE                     list their digests, for b3sum --check\n"
	      "  -t N   threads (4)\n", stderr);
	return 2;
}

int main(int argc, char **argv)
{
	int op = 'x', nthreads = 4;
	for (int c; (c = getopt(argc, argv, "+lTHt:")) != -1;)
		switch (c) {
		case 'l': case 'T': case 'H':
			if (op != 'x')
				return usage();
			op = c;
			break;
		case 't': nthreads = atoi(optarg); break;
		default: return usage();
		}
	argc -= optind;
	argv += optind;
	if (argc < (op == 'x' ? 2 : 1) || (argc > 1 && (op == 'l' || op == 'H')) || nthreads < 1 || nthreads > 1024)
		return usage();
	g_ar = argv[0];
	uint64_t t0 = now_ns();
	open_parts();
	read_index();
	if (op == 'l' || op == 'H') {
		if (op == 'l')
			list();
		else
			for (size_t i = 0; i < g_h->nfiles; i++)
				if (!(g_f[i].flags & AR_INCOMPLETE))
					ar_print_digest(stdout, g_f[i].digest, g_name[i]);
		if (fflush(stdout) || ferror(stdout))
			die("writing the list");
		return 0;
	}

	char **names = argv + (op == 'x' ? 2 : 1);
	int nnames = argc - (op == 'x' ? 2 : 1);
	g_want = xcalloc(g_h->nfiles, 1);
	if (!nnames)
		memset(g_want, 1, g_h->nfiles);
	for (int k = 0; k < nnames; k++) {
		size_t lo = 0, hi = g_h->nfiles;
		while (lo < hi) {
			size_t m = (lo + hi) / 2;
			if (strcmp(g_name[m], names[k]) < 0)
				lo = m + 1;
			else
				hi = m;
		}
		if (lo == g_h->nfiles || strcmp(g_name[lo], names[k]))
			BROKEN("%s: not in the archive; nothing was restored", names[k]);
		g_want[lo] = 1;
	}
	if (op == 'x')
		open_outdir(argv[1]);
	plan();
	uint64_t t1 = now_ns();
	pthread_t *t = xcalloc((size_t)nthreads, sizeof *t);
	for (int i = 0; i < nthreads; i++)
		if ((errno = pthread_create(&t[i], NULL, worker, NULL)))
			die("pthread_create");
	for (int i = 0; i < nthreads; i++)
		pthread_join(t[i], NULL);
	uint64_t t2 = now_ns();
	if (g_out >= 0 && (syncfs(g_out) || fsync(g_out)))
		die("syncing %s", argv[1]);
	uint64_t t3 = now_ns();

	double mib = (double)atomic_load(&g_bytes) / 1048576, all = (double)(t3 - t0) / 1e9;
	printf("%s %zu files (%.1f MiB), all digests right\n", op == 'x' ? "restored" : "checked ", atomic_load(&g_good), mib);
	printf("read     %.1f MiB in %zu of %" PRIu64 " blocks\n", (double)atomic_load(&g_readbytes) / 1048576, g_ntodo, g_h->nblocks);
	printf("time     %.3f s: index %.3f, files %.3f, sync %.3f; %.0f MiB/s\n", all, (double)(t1 - t0) / 1e9,
	       (double)(t2 - t1) / 1e9, (double)(t3 - t2) / 1e9, mib / all);
	if (atomic_load(&g_bad)) {
		fprintf(stderr, "unstream: %u file(s) NOT %s\n", atomic_load(&g_bad), op == 'x' ? "restored" : "right");
		return 1;
	}
	return 0;
}
