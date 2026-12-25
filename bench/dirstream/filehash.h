/*
 * BLAKE3 of many files at once, from pieces that arrive in any order and on
 * any thread. Used to write an archive and to check one.
 *
 * A piece is cut into runs: whole subtrees of its file's BLAKE3 tree. Their
 * chaining values need only their bytes and their offset, so each piece is
 * hashed as it arrives, and the tree above them once the file is complete.
 * A piece must start at a multiple of 1 KiB, and end at one or at the end of
 * its file; together the pieces must cover the file exactly once.
 *
 *   for every piece:  fh_expect(&h[file], size, off, len);
 *   fh_ready(h, nfiles);
 *   for every piece:  if (fh_piece(&h[file], off, len, data)) h[file].digest is ready
 *
 * or fh_lost() for a piece whose bytes cannot be had.
 */
#ifndef FILEHASH_H
#define FILEHASH_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../levelup/b3tree/b3tree.h"
#include "../levelup/sort/radix.h"

typedef struct {
	uint64_t off, len;
	uint8_t cv[B3_OUT];
} fh_run;

typedef struct {
	fh_run *run;			/* room for exactly the runs this file will have */
	uint64_t size;
	atomic_ullong left;		/* bytes still to arrive */
	atomic_uint nrun;
	atomic_int bad;			/* a piece was lost: the digest means nothing */
	uint8_t digest[B3_OUT];
} fh_file;

#define FH_OFF(x) ((x).off)
RADIX_DEFINE(fh_sort_runs, fh_run, FH_OFF)

/* The length of the run at a, in a piece ending at b. */
static inline uint64_t fh_run_len(uint64_t a, uint64_t b)
{
	uint64_t n = (uint64_t)1 << 20;
	while (n > B3_CHUNK && (a % n || a + n > b))
		n >>= 1;
	return n < b - a ? n : b - a;		/* a file's last chunk may be short */
}

static inline void fh_expect(fh_file *h, uint64_t size, uint64_t off, uint64_t len)
{
	h->size = size;
	if (len != size)
		for (uint64_t b = off + len; off < b; off += fh_run_len(off, b))
			atomic_fetch_add_explicit(&h->nrun, 1, memory_order_relaxed);
}

/* 0, or -1 if out of memory. Empty files get their digest here. */
static inline int fh_ready(fh_file *h, size_t nfiles)
{
	size_t total = 0;
	for (size_t i = 0; i < nfiles; i++)
		total += atomic_load(&h[i].nrun);
	fh_run *r = malloc((total ? total : 1) * sizeof *r);
	if (!r)
		return -1;
	for (size_t i = 0; i < nfiles; i++) {
		h[i].run = r;
		r += atomic_load(&h[i].nrun);
		atomic_store(&h[i].nrun, 0);
		atomic_store(&h[i].left, h[i].size);
		if (!h[i].size)
			b3_hash((const uint8_t *)"", 0, h[i].digest);
	}
	return 0;
}

/* The chaining value of [off, off + len), from the n runs that make it up. */
static inline void fh_subtree(const fh_run *r, size_t n, uint64_t off, uint64_t len, uint8_t cv[B3_OUT], int root)
{
	if (n == 1 && !root) {
		memcpy(cv, r->cv, B3_OUT);
		return;
	}
	uint64_t mid = b3_left_len(len);
	size_t lo = 0, hi = n;
	while (lo < hi) {			/* the first run of the right half */
		size_t m = (lo + hi) / 2;
		if (r[m].off < off + mid)
			lo = m + 1;
		else
			hi = m;
	}
	uint8_t a[B3_OUT], b[B3_OUT];
	fh_subtree(r, lo, off, mid, a, 0);
	fh_subtree(r + lo, n - lo, off + mid, len - mid, b, 0);
	(root ? b3_root_parent : b3_parent)(a, b, cv);
}

/* 1 if this was the file's last piece. Then, unless it is bad, its digest is ready. */
static inline int fh_arrived(fh_file *h, uint64_t len)
{
	if (atomic_fetch_sub(&h->left, len) != len)
		return 0;
	size_t n = atomic_load(&h->nrun);
	if (!atomic_load(&h->bad) && n) {
		fh_run *tmp = malloc(n * sizeof *tmp);
		if (!tmp)
			abort();
		fh_sort_runs(h->run, n, tmp);
		free(tmp);
		fh_subtree(h->run, n, 0, h->size, h->digest, 1);
	}
	return 1;
}

static inline int fh_piece(fh_file *h, uint64_t off, uint64_t len, const uint8_t *data)
{
	if (len == h->size)
		b3_hash(data, len, h->digest);
	else
		for (uint64_t a = off, b = off + len, n; a < b; a += n) {
			n = fh_run_len(a, b);
			fh_run *r = &h->run[atomic_fetch_add(&h->nrun, 1)];
			r->off = a;
			r->len = n;
			b3_subtree(data + (a - off), n, a, r->cv);
		}
	return fh_arrived(h, len);
}

static inline int fh_lost(fh_file *h, uint64_t len)
{
	atomic_store(&h->bad, 1);
	return fh_arrived(h, len);
}

#endif
