/*
 * What dirstream -i puts after the stream, and unstream reads. A test format:
 * no compatibility is promised, and a reader refuses any other version.
 *
 *   part 1 .. n-1   blocks, end to end
 *   part n          blocks, [skippable frame header,] index, trailer
 *
 * A block holds pieces of files, end to end; with zstd each is one frame, and
 * the index and trailer are then wrapped in one skippable frame, so the parts
 * still decompress with plain zstd. The trailer is the last thing in the last
 * part, so it is found from the size of the file alone.
 *
 * The index is a head, then four tables in this order: files, pieces, blocks,
 * names. Nothing that follows from something else is stored:
 *   - where a table starts follows from the counts in the head;
 *   - a file's pieces and name follow those of the file before it;
 *   - a piece's place in its file follows the piece before it;
 *   - a block starts where the one before it in its part ended.
 * Files are in strictly ascending byte order of name, so one can be found by
 * binary search and no name occurs twice.
 *
 * All integers are little-endian, and so must the machine be.
 */
#ifndef ARCHIVE_H
#define ARCHIVE_H

#include <stdint.h>
#include <stdio.h>

#include "../levelup/b3tree/b3tree.h"

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "little-endian only"
#endif

#define AR_VERSION	1u
#define AR_CUT		4096u		/* files are only cut at multiples of this */
#define AR_MAXBLOCK	(1u << 30)
#define AR_SKIPPABLE	0x184D2A50u	/* zstd's magic number for a frame to skip; then a u32 length */

#define AR_HEAD_MAGIC	"\211DSI\r\n\032\n"	/* as PNG's: shows most kinds of mangling */
#define AR_TRAILER_MAGIC	"\211DST\r\n\032\n"

typedef struct {
	char magic[8];
	uint32_t version;
	uint32_t codec;			/* 0: blocks as they are; 1: a zstd frame each */
	uint64_t nfiles, npieces, nblocks, names_len;
	uint64_t skipped;		/* directory entries that were not regular files */
} ar_head;

typedef struct {
	uint64_t size;
	int64_t mtime_ns;
	uint32_t npieces, name_len;
	uint32_t mode, uid, gid;	/* mode: permission bits only */
	uint32_t flags;
	uint8_t digest[B3_OUT];		/* BLAKE3 of the contents; zeros if AR_INCOMPLETE */
} ar_file;

#define AR_INCOMPLETE	1u		/* it was there, but was not read, or not all of it */

typedef struct { uint32_t block, boff, len; } ar_piece;
typedef struct { uint32_t part, stored, raw; } ar_block;	/* part: from 0 */

typedef struct {
	char magic[8];
	uint32_t version;
	uint32_t parts;
	uint64_t index_off, index_len;	/* in this part; the trailer follows at once */
	uint8_t index_digest[B3_OUT];
	uint8_t self[B3_OUT];		/* BLAKE3 of the trailer up to here */
} ar_trailer;

_Static_assert(sizeof(ar_head) == 56 && sizeof(ar_file) == 72 && sizeof(ar_piece) == 12 &&
	       sizeof(ar_block) == 12 && sizeof(ar_trailer) == 96, "no padding");

/* One line as b3sum prints it, for b3sum --check: odd names start with a backslash. */
static inline void ar_print_digest(FILE *o, const uint8_t digest[B3_OUT], const char *name)
{
	char hex[2 * B3_OUT + 3];
	for (unsigned k = 0; k < B3_OUT; k++) {
		hex[2 * k] = "0123456789abcdef"[digest[k] >> 4];
		hex[2 * k + 1] = "0123456789abcdef"[digest[k] & 15];
	}
	hex[2 * B3_OUT] = hex[2 * B3_OUT + 1] = ' ';
	hex[2 * B3_OUT + 2] = 0;
	for (const char *c = name; *c; c++)
		if (*c == '\\' || *c == '\n' || *c == '\r') {
			fputc('\\', o);
			break;
		}
	fputs(hex, o);
	for (; *name; name++)
		if (*name == '\\' || *name == '\n' || *name == '\r')
			fprintf(o, "\\%c", *name == '\n' ? 'n' : *name == '\r' ? 'r' : '\\');
		else
			fputc(*name, o);
	fputc('\n', o);
}

#endif
