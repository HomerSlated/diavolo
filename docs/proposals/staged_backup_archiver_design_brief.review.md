# Review: "Two-Phase Staged Backup & Asset Archiver" brief

Status: **informational. This is not a design.** The brief beside this file
(`staged_backup_archiver_design_brief.md`, received 2026-12-25, kept unedited) is a
source of ideas that kgr wants to implement. It is not the design Diavolo will use.
Each assertion below is challenged. Only what survives scrutiny, and best meets
Diavolo's requirements, will be carried into `docs/design/`.

Where the brief conflicts with `docs/design/0001-archive-layout.md`, remember that
0001 is itself a draft. A conflict is a choice for kgr, not a refutation.

Evidence cited:

- **accbench**: `bench/access`; runs `20261225-121815` and `-135732`, kernel 7.4.
- **The project brief**: `~/Documents/diavolo-project-brief.md`, cited by PART.

## Summary

| Survives | Survives modified | Fails as stated |
|---|---|---|
| unified full/differential/incremental model | two-phase capture, as an optional *repack into a new archive* | the catalogue as the single store of names and trees |
| change detection by (inode, size, mtime, ctime) | dedup: file-level first; FastCDC only if measured to pay | zero-copy I/O alongside inline hashing or encryption |
| codec, cipher and parity IDs in the format | asset metadata: cache intrinsic facts by digest, key judgment by identity | storing everything raw first to save time, when the target is a hard disk |
| small-file packing; self-describing containers | RW mount: overlayfs over the read-only mount | unauthenticated stream encryption in Phase 1 |
| hooks that shell out (clamd INSTREAM) | FTS5 search as a derived, rebuildable projection | in-place promotion and compaction (not immutable) |
| retention with a "protected" flag | parity: per archive, and never mistaken for a second copy | deletions are never addressed |
| | VFS crawl in disk order, with many reads in flight | |

## 1. The thesis: capture first, optimise later

**Claim.** CPU-heavy work done inline slows the initial backup, so the brief defers
chunking, compression, dedup and encryption to Phase 2.

**Challenges.**

- **The premise fails for a hard-disk target (measured 2026-12-25).** Writing
  4.4 GiB of game data to Aladdin with `bench/dirstream`, fully cold:

  | inline compression | time | written |
  |---|---|---|
  | none | 35.1 s | 4,463 MiB |
  | zstd level 1 | 20.7 s | 2,624 MiB |
  | zstd level 3 | 19.4 s | 2,440 MiB |

  Inline compression makes this backup faster, not slower: the disk takes about
  127 MiB/s whatever it is given, so less data is less time. The CPU was never
  the limit at these levels.
- **Inline BLAKE3 costs almost nothing cold**, on accbench's evidence: rawsort
  takes 1.35 s with hashing on tiny-aged, against 1.30 s without (2026-10-01).
- **What dump suggested was about zlib.**
  - dump's measured 55 MB/s on the 233 GiB L0 ran with `-z` (zlib).
  - The project brief calls that "data-limited", but zlib may well have been the
    limit. That supports the brief's thesis *for zlib*.
  - It said nothing about zstd at levels 1 to 3, which run several times faster.
- **Staging multiplies the I/O on the target.** Phase 1 writes everything
  uncompressed, then Phase 2 reads it back and writes it again.
  - On one HDD target that is about 2–3× the bytes moved.
  - Phase 2's reads and writes also compete for the same spindle.
  - It needs free space for a full uncompressed copy: about 305 GB for an L0.
- **Phase 1 already gives what the brief sells.** The archive "is immediately
  readable, searchable, and FUSE-mountable upon Phase 1 completion". A single-phase
  archive with an index (D1, D2) has those properties too.

**What survives.** Fast capture with optional later optimisation, done without
mutating anything: a `repack` that reads archive N and writes a new archive N′
(compressed, deduplicated or encrypted), verifies it, then retires N through the
existing verify-gated pruning. This also suits a fast target and a slow codec, such
as an NVMe stage and xz.

**Where the thesis could still hold.** A target faster than the codec. The source
SSD reads at about 528 MiB/s, and level 3 only just keeps up with that on six
threads; a faster source and target would need level 1, or a later repack.
Data that does not compress gains nothing either way.

## 2. Requirement 3, "Fastest archive creation": VFS crawl plus FIEMAP sort

**Corrected 2026-12-25.** This section first said the claim fails, because
accbench's `handle` method took 12.75 s on tiny-aged against 1.35 s for
`rawsort`. That compared one read at a time with merged reads. The missing
ingredient was reads in flight, not raw access to the disk.

**Claim.** An inode- or extent-sorted VFS crawl gives peak read performance and
"maximizes NVMe queue depth".

**What the measurements say now.** `bench/dirstream` does what the brief
describes, a VFS crawl sorted by FIEMAP, with 32 reads in flight. Fully cold:

| source | through the VFS, 32 in flight | raw disk (`rawsort --ahead 64`) |
|---|---|---|
| 100,000 tiny files, aged | 1.39 s | 0.92 s |
| 5,467 files, 4.4 GiB | 528 MiB/s | not run; about 530 MiB/s is the SSD's limit |

The two tiny sets are alike but not the same files, and `rawsort` also hashed.

- **The claim survives, with reads in flight added.** Sorting alone does not
  give them: it cuts seeks and helps merging, but only concurrency overlaps the
  waiting. With one read at a time the same tool took 3.4 s.
- **Raw access is still faster on masses of tiny files**, by about a third here,
  since it opens nothing. For larger files both reach the SSD's limit.
- **VFS costs less to use.** It needs no root, works on any filesystem, and
  cannot disagree with data not yet written back.

**Not measured.** A recursive crawl of a whole filesystem (about 900,000 paths),
and a hard disk as the source.

**What survives.** Read in disk order with many reads in flight. VFS is a real
candidate for the main path, not only a fallback; raw parsing has to earn its
place on whole-filesystem runs, or on what only it can offer (dump's access to a
snapshot without mounting it).

## 3. "Zero-copy I/O (io_uring / copy_file_range)"

**This contradicts the brief's own pipeline.**

- `copy_file_range` and `splice` move bytes without user space seeing them.
- Inline BLAKE3 (requirement 8) and inline encryption (§4.1.6) both need the bytes
  in user memory.
- **Zero-copy and inline hashing are mutually exclusive** for the same bytes.
- io_uring is not zero-copy for buffered reads either. It cuts syscall and wake-up
  costs, not the copy out of the page cache.

**What survives.** io_uring, with registered buffers, for queue depth. Zero-copy
only for an unhashed passthrough, and only from a frozen source (the iomap
bounce-buffer note, 2026-11-04).

## 4. One mutable catalogue for every snapshot

**Claim.** `catalog.db` (SQLite in WAL mode) holds snapshots, trees, extents, tags
and logs for the whole repository. Pack footers let the catalogue be rebuilt
"without external state".

**Challenges.**

- **Losing the catalogue is fatal.**
  - Pack footers map `hash → offset` only.
  - Hot records carry only a `file_version_id`.
  - Names, trees and the file → chunk maps exist only in `catalog.db`.
  - A "rebuild" from the footers recovers a bag of chunks with no names, no file
    order, and no way to tell which chunks form which file.
  - Parity does not cover the catalogue.
- **The brief contradicts itself.** Row 2 says the index is "stored inside the
  archive", but §3.1 makes it a separate file.
- **One file for every snapshot shares one fate.** That is the arrangement 0001 D1
  rejected (PART 4 gap 9).
- **Durability ordering is unspecified.** The sequence must be:
  1. fsync the new pack and its directory;
  2. commit the catalogue;
  3. only then unlink the hot segment.

  Without that order, a crash can leave the catalogue pointing at bytes that never
  reached the disk.
- **WAL on the target filesystem is unverified.** WAL needs a working
  shared-memory `-shm` mmap and correct locking. On Aladdin (NTFS, through the new
  in-kernel driver) neither is verified.
- **The catalogue holds every path name and content hash,** and the brief specifies
  no encryption for it.

**What survives.**

- A *per-archive*, sealed index (D2, D5, D9), with an SQLite catalogue as a
  **derived, rebuildable** view across archives. The rescue `catalogue.sqlite`
  already works this way.
- Pack footers that describe their own contents. D6's DATA blocks already carry
  `ino` and `file_offset`, so contents can be salvaged by inode.

## 5. Encryption

- **Phase 1 "AES-256-CTR / ChaCha20" is unauthenticated,** and so malleable. An
  attacker can flip plaintext bits undetected. The unkeyed BLAKE3 in the record
  header can be recomputed, so it is no defence.
- **"Each chunk prefixed with a 24-byte AEAD tag/header" cannot hold an AEAD's
  nonce and tag:**
  - XChaCha20-Poly1305 needs 24 + 16 = 40 bytes;
  - AES-256-GCM needs 12 + 16 = 28 bytes.
- **Unkeyed content hashes as chunk IDs leak** which known files a backup holds, to
  anyone who can read the catalogue. That matters unless the catalogue is
  encrypted, or the IDs are keyed MACs as Borg's are.

**What survives.** Authenticated encryption (AEAD) only, never bare CTR. Keyed chunk
IDs whenever encryption is on. The format reserves a cipher ID and a key-derivation
field now, as project brief PART 5 already requires.

## 6. Immutability: promotion, reclamation, compaction

The extent swap, segment unlinking and "packfiles … rewritten into compacted
packfiles" all modify or destroy stored backup data. That gives up dump's first
property ("output is append-only and immutable", project brief PART 3). It also
opens a window in which a crash or bug damages a snapshot that had already
verified.

The brief also specifies both `chunks.ref_count` and mark-and-sweep. Reference
counts drift after a crash. Pick mark-and-sweep, with the counts as a hint at most.

**What survives.** Retention by whole-archive deletion after verification. That is
`rescue`'s rotation today. With cross-archive dedup, deleting becomes garbage
collection, which is the true cost of dedup and should be weighed as such.

## 7. Deletions: not addressed

The brief never says how a restore removes files deleted since the previous
backup. That is Diavolo's founding requirement (README, project brief PART 4
gap 3).

`tree_entries` per snapshot *could* provide it if every snapshot records the
complete namespace, as 0001 D3 does. But the brief's incrementals "skip" unchanged
files, and it never says whether a skipped file still gets a tree entry. A design
that adopts any of this must state completeness normatively (D3's `completeness`
field).

## 8. Change detection and crash resume

- **The (inode, size, mtime_ns, ctime_ns) tuple survives.**
  - ctime cannot be set from user space, so it catches `touch -d` and restored
    mtimes.
  - Comparing for equality is sturdier than dump's "newer than the last dump date",
    which is exposed to clock skew (rescue's `clock_gate` exists for this reason).
- **"Truncate tails past the last WAL checkpoint" is the wrong boundary.**
  - Durability comes at transaction commit. Checkpointing only folds the WAL into
    the main database.
  - Resuming "using already-hashed records" is valid only if the *same frozen
    snapshot* still exists.
  - LVM snapshots survive a reboot, but one can overflow or be recreated. Check the
    snapshot's identity before resuming, or the archive mixes two points in time.

## 9. Mounting

- **Read-only.** This matches v0.1 item 4. Serving metadata from the index without
  touching content is what D9's sidecar provides with the media absent.
- **Read-write with CoW and rollback.**
  - overlayfs, with the read-only FUSE mount as its lower layer and a scratch
    directory as its upper, should give CoW and discard-to-roll-back with *no
    format support*. That needs verifying: FUSE lower layers and xattr behaviour.
  - "Commit" then means taking a new incremental of the merged view, which yields a
    new immutable archive.
  - The brief's in-repository CoW delta segments are unnecessary for this.

## 10. Dedup, compression and parity as plug-ins

- **Format IDs for codec, cipher, chunker and parity survive.** D6 already has a
  codec enum. Rust traits become C function tables; the project is in C.
- **File-level dedup is nearly free and should come first.** Every inode already has
  a `content_digest` (D7). An incremental can reference *any* ancestor file with the
  same digest, not only the same inode, so renamed and moved files cost nothing.
- **FastCDC pays only for large files that change in part** (VM images, databases).
  Measure before adopting: the share of bytes in such files on the real filesystem,
  and the duplicate-chunk ratio between two consecutive L0s.
- **Parity on the same disk protects against bad sectors, not against losing the
  drive** (gap 9). It is never a substitute for a second copy.
  - Per archive, it fits immutability.
  - Per batch of packs that compaction later rewrites, it has to be regenerated
    each time.
  - C implementations: ISA-L for erasure coding, libzstd, liblz4, and libsodium for
    XChaCha20-Poly1305.
- **Small-file packing survives.** D6 reserves `offset_in_block` for it.

## 11. Metadata and asset management

- **Caching intrinsic facts (MIME type, EXIF) keyed by content digest survives, and
  improves on project brief PART 5.1.** A cache keyed by digest cannot go stale: new
  content is a new key. "Compute, never store" can become "store as a cache keyed by
  digest".
- **Judgment tags keyed by content hash fail.** The first edit loses the tag.
  - Key judgment by a stable object identity.
  - Keep the last-known path and digest as repair hints. The point of PART 5.1's
    "keyed by digest" was making renames repairable.
- **FTS5 full-text search survives** as a derived projection that can be rebuilt
  from the indexes, held in a sidecar or a local cache. It is never authoritative.
- **`legal_hold` becomes a "protected" flag:** pin a set so rotation never deletes
  it.
- **Two logs, both described as authoritative** (database and JSONL), will
  disagree. Make one canonical and derive the other.

## 12. Hooks

These survive, and match PART 5 ("shell out, never write ClamAV"). Pre- and
post-backup hooks are straightforward. Per-file scanning does not need Phase 2
staging: scan later from the archive's read-only mount, or tee into clamd's
INSTREAM during capture if its cost is measured and acceptable.

## Measurements that would settle the open claims

1. ~~**Codec throughput** against Aladdin's sustained write speed.~~ Answered
   2026-12-25: zstd levels 1 to 3 outrun it, so compress inline (§1).
2. **Duplicate content:** file-level duplicate bytes on Root2, and the
   FastCDC duplicate ratio between two consecutive L0s. This decides §10.
3. **SQLite WAL** on the NTFS target, if a catalogue ever lives there (§4).
4. **overlayfs over a FUSE lower layer:** CoW, xattrs and rollback (§9).
