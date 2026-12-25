# dirstream

Reads every file in one directory and writes the contents as one raw stream. It
is a test bed for Diavolo's capture path: the smallest thing that reads, buffers
and writes, to be extended one design idea at a time.

```sh
make                                  # needs gcc and libzstd-devel
build/dirstream DIR OUT               # OUT must not exist
build/dirstream -z 1 DIR OUT          # compressed; read it back with: cat OUT* | zstd -dc
build/dirstream -H SUMS DIR OUT       # and hash every file; check with: cd DIR && b3sum -c SUMS
build/dirstream DIR /dev/null         # all but the writing: the ceiling for the source
make test                             # also needs clang (ThreadSanitizer), python3, b3sum, zstd
```

- Not recursive. Only regular files are read. Symlinks, subdirectories and
  other entries are counted and skipped.
- The stream has no header, names or index. `-M FILE` writes a separate map of
  which bytes came from where, which is how the tests check the contents.
- Files are not in name order in the stream, and a fragmented file's pieces need
  not be together: the order is the order on disk.
- Output is one file, `OUT`, or `OUT.001`, `OUT.002`, ... if it needs more than
  one. The default limit is 4092 MiB, just under 4 GiB, so any filesystem takes
  it. `-s` changes it. Parts end between blocks, so most are a little smaller.
- Exit status: 0 complete; 1 some file could not be read in full (it is named,
  and any bytes already given a place are zeros); 2 failed, output removed.

## How it works

1. **Plan.** List the directory. Open every file, in inode order on several
   threads, for its size and its place on disk (FIEMAP, which needs no root).
   Cut files into pieces of at most 1 MiB, sort the pieces by disk address, and
   pack them into blocks. Each piece then has a fixed place in the stream,
   before any data is read.
2. **Copy.** 32 threads (`-t`) take the pieces in order and read each one
   straight into its place in a ring of 4 MiB blocks (`-b`), 128 MiB in all
   (`-m`). One thread writes finished blocks in order, with O_DIRECT (`-B` to go
   through the page cache). When the ring is full the readers wait, so memory
   stays bounded however large the directory is.

With `-z N`, a pool of threads (`-c`) sits between the two and turns each block
into one zstd frame, with a checksum. Each slot of the ring then also has room
for its frame, and the default ring is 256 MiB. The writer packs the frames end
to end and writes them in whole blocks. The output is split only between frames,
so every part is a valid `.zst` file by itself. How many parts it will take is
not known in advance, so they are numbered whenever more than one is possible,
and a lone `OUT.001` is renamed `OUT` at the end.

With `-H FILE`, every file gets its BLAKE3 digest, in `b3sum` format. Each reader
hashes its piece right after reading it, from its place in the block: what is
hashed is exactly what is written. A piece is a set of whole subtrees of its
file's BLAKE3 tree, so pieces can be hashed in any order (`../levelup/b3tree`).
The thread that hashes a file's last piece puts the tree together. For this,
files are only cut at multiples of 4 KiB, so a block that cannot be filled
exactly ends short. A file that could not be read in full gets no digest.

The size decides what is read and the disk address only decides the order, so
a wrong or missing address costs speed, not data. Holes are written as zeros.

From accbench it takes disk order and many reads in flight. It does not take
the raw device: that needs root, and on a mounted filesystem the device can
disagree with files not yet written back. The price is one open per file.

`-c` defaults to one thread per physical core. zstd runs out of cache before it
runs out of CPUs: with the source in RAM, level 3 did 546 MiB/s on 6 threads but
343 on 12, taking six times the cycles for the same instructions.

The `waits` line shows which side is the bottleneck. Readers waiting for a free
block means the output is slower; the writer waiting for a full one means the
input is.

## Measured

2026-12-25, SATA SSD (870 EVO), kernel 7.4. File data dropped from the cache
before each run, but **not inodes or directories**, which needs root. Read only
(`OUT` is `/dev/null`), medians of 2 (`assets`: 1 run):

| directory | files | `cat` | `-t 1` | `-t 4` | `-t 32` |
|---|---|---|---|---|---|
| tiny, aged (195 MiB) | 100,000 | 12.28 s | 3.37 s | 1.35 s | 1.32 s |
| octree (1,147 MiB) | 5,416 | 3.73 s | 3.61 s | 2.29 s | 2.19 s |
| assets (4,463 MiB) | 5,467 | 11.13 s | | | 8.50 s |

octree and assets are limited by the SSD, at about 525 MiB/s.

Fully cold (`drop_caches`), assets, one run each:

| output | time | speed | readers waiting |
|---|---|---|---|
| `/dev/null` | 8.46 s | 528 MiB/s | 0% |
| Aladdin (HDD, NTFS) | 35.12 s | 127 MiB/s | 93% |
| the same SSD | 36.68 s | 122 MiB/s | 64% |
| Aladdin, `-z 1` (1.70x) | 20.69 s | 216 MiB/s | 87% |
| Aladdin, `-z 3` (1.83x) | 19.38 s | 230 MiB/s | 85% |
| Aladdin, `-z 3 -H` | 19.37 s | 230 MiB/s | 85% |

127 MiB/s is Aladdin's own limit: reading the same files back from the same
place on the disk gave 131-135 MB/s, against 133 MB/s written. With `-z` the disk
still takes about 127 MiB/s, now of compressed data.

The tiny directory, also fully cold: 1.39 s to `/dev/null`, of which 0.28 s is
the plan (0.07 s with the inodes cached).

Compression, output discarded, warm metadata (`octree`: median of 2):

| level | octree, time | smaller by | assets, time | smaller by |
|---|---|---|---|---|
| none | 2.19 s | | 8.42 s | |
| 1 | 2.21 s | 2.86x | 8.47 s | 1.70x |
| 3 | 2.59 s | 2.92x | 8.58 s | 1.83x |
| 6 | | | 19.84 s | 1.87x |

Level 1 costs nothing: the SSD is still the limit. Blocks of 1 or 16 MiB instead
of 4 changed the size by under 1% at level 1.

Hashing (`-H`), output discarded, warm metadata:

| directory | without | with `-H` | with `-H -z 3` |
|---|---|---|---|
| assets | 8.41 s | 8.41 s | 8.43 s |
| octree | 2.20 s | 2.20 s | 2.30 s |
| tiny (100,000 files) | 1.15 s | 1.18 s | 1.18 s |

**Do not compare write speeds on this SSD.** Plain 4 MiB O_DIRECT writes, with
nothing else running, varied from 147 to 350 MB/s depending on how much had
just been written to it.
