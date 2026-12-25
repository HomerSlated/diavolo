# Technical Design Brief: Two-Phase Staged Backup & Asset Archiver

**Document Version:** 1.0 (Conceptual Architecture)  
**Date:** December 25, 2026  
**Architecture Paradigm:** Two-Phase Staged Pipeline (Hot Ingestion Journal + Cold Content-Addressed Packfile Vault + Embedded SQLite/B-Tree Catalog)

---

## 1. Executive Summary & Architectural Thesis

Traditional archival and backup utilities force trade-offs between ingestion speed, random-access search, deduplication, and filesystem mounting:

* **Sequential Stream Archivers (`tar`, `cpio`)** ingest quickly onto linear media, but lack central indexes, block random-access FUSE mounting, and break deduplication when wrapped in solid compression.
* **Raw Block/Inode Dumpers (`UNIX dump`)** achieve peak disk read performance via inode-ordered traversal and QFA/DAF indexing, but are tightly coupled to specific filesystem internals, struggle with path-level include/exclude rules, and do not cleanly support content-defined deduplication or copy-on-write (CoW) mutable mounts.
* **Pure Content-Addressed Chunk Stores (`Borg`, `Restic`)** excel at deduplication and snapshots, but suffer slower initial backup windows when CPU-heavy chunking, compression, and encryption run inline with disk reads.

### Chosen Solution: The Staged Hybrid Pipeline
To satisfy all functional and performance requirements without architectural contradictions, this system separates **data capture** from **data optimization** into two asynchronous phases backed by a unified **Embedded Relational/B-Tree Catalog (`SQLite` in WAL mode or `Redb`)**:

1. **Phase 1 — Hot Foreground Capture (Ingestion Journal):** Performs an inode-sorted VFS crawl, applies include/exclude filters, computes inline **BLAKE3** checksums, captures full POSIX/Windows metadata and asset management attributes, and streams data sequentially into pre-allocated **Staging Segments** with optional fast stream encryption. The archive is immediately readable, searchable, and FUSE-mountable upon Phase 1 completion.
2. **Phase 2 — Cold Background Consolidation (Packfile Vault):** Executes at idle I/O and CPU priority (`ionice` / `nice`). Background workers run external per-file hooks (e.g., virus scanners), apply FastCDC content-defined chunking, deduplicate via BLAKE3 hashes, compress and encrypt unique chunks into immutable **Cold Packfiles**, generate **Reed-Solomon parity**, and atomically swap extent pointers in the catalog.

---

## 2. Core Design Objectives & Requirement Mapping

| # | Requirement | Architectural Mechanism |
| :--- | :--- | :--- |
| **1** | **Fastest Read Speed** | Direct `pread()` byte-offset reads from Staging Segments or Cold Packfiles; zero linear stream scanning. |
| **2** | **Fastest Record Search** | Embedded B-tree index (`SQLite` + `FTS5` full-text search + `JSONB`) stored inside the archive and optionally cached locally. |
| **3** | **Fastest Archive Creation** | Phase 1 inode/extent-sorted sequential reads (`FIEMAP`), zero-copy I/O (`io_uring` / `copy_file_range`), and deferred heavy compression/dedup. |
| **4** | **Mountable Archives (RO/RW + CoW Rollback)** | FUSE driver backed by catalog extent pointers. Writes create immutable **CoW Delta Segments** and child snapshots; rollback discards the delta. |
| **5** | **Modular Compression, Encryption, Parity & Dedup** | Pluggable pipeline traits (`Chunker`, `Compressor`, `Cipher`, `ErasureCoder`) configured per repository or storage tier. |
| **6** | **Inbuilt Backup Rotation** | Snapshot-based retention engine (GFS, time-window, count-based) paired with Phase 2 mark-and-sweep packfile compaction. |
| **7** | **Full, Differential & Incremental Backups** | Unified snapshot model differing only in baseline comparison target (all files vs. `N_full` vs. `N-1`). |
| **8** | **BLAKE3 Checksums** | Single-pass SIMD-parallel BLAKE3 hashing during Phase 1 ingestion; doubles as deduplication key, bit-rot verifier, and Merkle root. |
| **9** | **Exclude & Include Filters** | Evaluated during the Phase 1 VFS directory tree walk prior to inode sorting and data reads. |
| **10** | **External Program Hooks** | Per-backup pre/post lifecycle hooks plus asynchronous Phase 2 per-file streaming hooks (via Unix domain socket/FD passing) to avoid double disk reads. |
| **11** | **Comprehensive Logging** | Structured append-only audit log stored both inside the catalog database and mirrored to external JSONL log files. |
| **12** | **Full Metadata & Asset Management** | Dual-layer metadata model preserving 100% OS filesystem fidelity alongside extensible user tags, media/EXIF metadata, legal holds, and scan states. |

---

## 3. System Architecture & Storage Layout

### 3.1 Repository Directory Structure
```text
/backup-vault/
├── vault.toml                 # Repository config (cipher, chunker params, parity ratio, rotation policy)
├── catalog.db                 # Primary SQLite WAL database (snapshots, trees, extents, asset tags, logs)
├── catalog.db-wal             # Active Write-Ahead Log
├── staging/                   # Phase 1 Hot Ingestion & FUSE CoW Delta Segments
│   ├── seg_00000001.hot       # Pre-allocated sequential segment (raw or stream-encrypted)
│   └── cow_00000002.hot       # Mutable FUSE mount delta segment
├── packfiles/                 # Phase 2 Cold Immutable Storage
│   ├── batch_0001/
│   │   ├── pack_0001.pak      # Compressed + encrypted deduplicated chunk container (64–256 MB)
│   │   ├── pack_0002.pak
│   │   └── batch_0001.par     # Reed-Solomon erasure coding parity file for batch_0001
└── logs/
    └── audit_2026-12.jsonl    # Mirrored structured event log
```

### 3.2 Binary Container Formats

#### A. Hot Staging Segment (`*.hot`)
Optimized for sequential append speed during Phase 1 and FUSE CoW writes:
* **Segment Header (64 bytes):** Magic bytes, format version, Segment UUID, creation timestamp, encryption header/nonce.
* **Record Frames (Back-to-Back):**
  * `Record Header`: `file_version_id` (u64), `raw_length` (u64), `flags` (u32), `blake3_hash` (32 bytes).
  * `Payload`: Raw file bytes (or stream-encrypted bytes using `ChaCha20` / `AES-CTR`).
* **Segment Footer:** Optional recovery index mirroring catalog offsets in case `catalog.db` requires reconstruction.

#### B. Cold Packfile (`*.pak`)
Optimized for immutability, deduplication, and random access:
* **Packfile Header (64 bytes):** Magic bytes, Packfile ID, cipher ID, compression codec ID.
* **Encrypted/Compressed Chunks:** Back-to-back variable-length blobs (`FastCDC` chunks), each prefixed with a 24-byte AEAD authentication tag/header.
* **Packfile Footer Index:** Sorted table of `(blake3_hash, byte_offset, compressed_len, uncompressed_len)` enabling standalone disaster-recovery catalog rebuilding without external state.

---

## 4. Detailed Two-Phase Execution Pipeline

### 4.1 Phase 1: Foreground Capture (Hot Ingestion)
1. **Pre-Backup Hooks (`#10`):** Execute configured pre-backup commands (e.g., database dumps, VM quiescing).
2. **Filesystem Snapshot:** Attempt atomic OS snapshot (`LVM`, `ZFS`, `Btrfs`, `VSS`) to guarantee point-in-time consistency.
3. **VFS Crawl & Filtering (`#9`):** Traverse target directories, evaluating `.gitignore`-style glob/regex include and exclude rules.
4. **Physical Locality Sorting (`#3`):** Query inode numbers and physical disk block offsets (`ioctl(FS_IOC_FIEMAP)` on Linux; MFT record numbers on NTFS). Sort the file ingestion queue by physical disk order to eliminate random seek thrashing on HDDs and maximize NVMe queue depth.
5. **Change Detection (`#7`):**
   * **Full:** Queue all filtered files.
   * **Incremental:** Skip files matching `(inode, size, mtime_ns, ctime_ns)` in snapshot `N-1`.
   * **Differential:** Skip files matching `(inode, size, mtime_ns, ctime_ns)` in the latest Full snapshot `N_full`.
6. **Streaming Ingestion & Hashing (`#3`, `#8`):**
   * Read files sequentially into pre-allocated `.hot` segments.
   * Compute **BLAKE3** in parallel across worker threads while data is hot in CPU L2/L3 cache.
   * Optional at-rest protection: Encrypt stream inline with hardware-accelerated `AES-256-CTR` or `ChaCha20` so plaintext never touches backup media.
   * Commit file metadata and `(segment_id, offset, length)` extents to `catalog.db` in batched transactions (e.g., every 5,000 files).

### 4.2 Phase 2: Asynchronous Background Consolidation (Cold Vault)
Runs automatically after Phase 1 completes (or on a configurable schedule) using low-priority OS scheduling (`SCHED_IDLE` / `IOPRIO_CLASS_IDLE`):

1. **Per-File External Hooks (`#10`):** Stream file payloads from `.hot` segments over a local Unix socket or pipe to external tools (e.g., `clamd`, media metadata extractors). Update asset status in `catalog.db` (`clean`, `quarantined`, `hook_failed`).
2. **Content-Defined Chunking & Deduplication (`#5`):** Slice staged files using **FastCDC** (configurable target chunk size, e.g., 16 KB–1 MB). Query `catalog.db` chunk table by BLAKE3 hash; discard chunks already present in Cold Packfiles.
3. **Modular Compression & Authenticated Encryption (`#5`):** Compress unique chunks (`None`, `LZ4`, `Zstd`, `XZ`) and encrypt (`None`, `XChaCha20-Poly1305`, `AES-256-GCM`) before writing to a new `.pak` file.
4. **Atomic Extent Promotion:** Within a single SQLite transaction:
   * Insert new chunk records into `chunks`.
   * Replace file extent pointers in `file_extents` from `.hot` segment offsets to `.pak` chunk sequences.
   * Mark the `.hot` segment as `reclaimable`.
5. **Safe Segment Reclamation:** Once active FUSE file handles referencing a `reclaimable` `.hot` segment drop to zero, unlink the segment file.
6. **Erasure Coding / Parity Generation (`#5`):** Once a batch of `N` Cold Packfiles seals (e.g., 10 x 128 MB), generate `M` Reed-Solomon parity files (`reed-solomon-simd`) to survive disk sector corruption or entire packfile loss.

---

## 5. Metadata & Asset Management Schema

The embedded `catalog.db` unifies low-level OS filesystem semantics with high-level Digital Asset Management (DAM) capabilities:

### 5.1 Core Tables
* **`snapshots`**: `snapshot_id`, `parent_snapshot_id`, `backup_type` (`FULL | DIFF | INC | COW_MOUNT`), `created_at`, `hostname`, `root_path`, `status` (`HOT | CONSOLIDATING | COLD | SEALED`), `retention_tier`, `legal_hold` (bool).
* **`inodes_meta`**: `meta_id`, `mode`, `uid`, `gid`, `size`, `atime_ns`, `mtime_ns`, `ctime_ns`, `btime_ns`, `nlink`, `symlink_target`, `posix_acls_blob`, `xattrs_blob`, `win_sd_blob`, `sparse_map_blob`.
* **`tree_entries`**: `snapshot_id`, `entry_id`, `parent_entry_id`, `name`, `path_hash`, `meta_id`, `blake3_file_hash`.
* **`file_extents`**: `entry_id`, `extent_index`, `logical_offset`, `length`, `storage_tier` (`HOT | COLD`), `container_id`, `container_offset`, `chunk_blake3`.
* **`chunks`**: `chunk_blake3` (PK), `packfile_id`, `packfile_offset`, `compressed_len`, `uncompressed_len`, `cipher_id`, `codec_id`, `ref_count`.

### 5.2 Asset Management & Audit Tables
* **`asset_attributes`**: `blake3_file_hash` (PK), `mime_type`, `media_meta_jsonb` (EXIF, audio/video codecs, document properties), `av_scan_status`, `av_scanned_at`, `custom_jsonb`.
* **`asset_tags`**: `blake3_file_hash`, `tag_key`, `tag_value` (indexed for instant key-value filtering).
* **`asset_fts` (SQLite FTS5 Virtual Table)**: Full-text index over filenames, paths, tags, and extracted text/EXIF descriptions.
* **`audit_log`**: `log_id`, `timestamp_ns`, `job_id`, `phase`, `severity`, `event_code`, `target_path`, `details_jsonb`.

---

## 6. FUSE Mounting, Read/Write Mode & CoW Rollback

### 6.1 Read-Only Mounting
* The FUSE daemon reads exclusively from `catalog.db` to serve `lookup()`, `getattr()`, and `readdir()` calls in microseconds without touching `.hot` or `.pak` files.
* `read(fh, offset, size)` resolves logical file offsets through `file_extents` and issues direct `pread()` calls against the underlying `.hot` segment or decrypts/decompresses only the specific `.pak` chunks covering `[offset, offset + size)`.

### 6.2 Read-Write Mounting with Copy-on-Write (CoW) Rollback
1. **Mount Initialization:** Mounting snapshot `S_base` in `--rw` mode creates an ephemeral child snapshot `S_mount` (`backup_type = COW_MOUNT`, `parent = S_base`) and opens a dedicated `cow_*.hot` delta segment.
2. **Copy-on-Write Mutations:**
   * Modifying bytes within an existing file writes only the altered block/chunk to `cow_*.hot` and splits/updates that file's rows in `file_extents` under `S_mount`.
   * Creating, renaming, or deleting files updates only `tree_entries` under `S_mount`. `S_base` and all `.pak` files remain 100% immutable.
3. **Rollback or Commit on Unmount:**
   * **Discard / Rollback:** Deletes `S_mount` rows from `catalog.db` and unlinks `cow_*.hot`. Zero impact on historical data.
   * **Commit / Save:** Promotes `S_mount` to a permanent `DIFF` or `INC` snapshot and queues `cow_*.hot` for Phase 2 background consolidation.

---

## 7. Modular Pluggable Interfaces

To support interchangeable algorithms (`#5`), internal subsystems communicate through strict trait/interface boundaries:

* **`Chunker`:** `FixedSizeChunker(block_size)` | `FastCDCChunker(min, avg, max)`
* **`Compressor`:** `NullCodec` | `LZ4Codec` | `ZstdCodec(level)` | `XZCodec(level)`
* **`Cipher`:** `NullCipher` | `ChaCha20Poly1305` | `XChaCha20Poly1305` | `Aes256Gcm`
* **`ParityCoder`:** `NullParity` | `ReedSolomonSimd(data_shards, parity_shards)`
* **`HookRunner`:** `SubprocessHook` | `UnixSocketStreamHook` (for persistent daemons like `clamd`)

---

## 8. Backup Rotation & Crash Resilience

### 8.1 Snapshot Rotation & Garbage Collection (`#6`)
* **Retention Policy Engine:** Evaluates snapshots against configurable rules (e.g., *keep last 24 hourly, 7 daily, 4 weekly, 12 monthly*), automatically skipping snapshots flagged with `legal_hold = true`.
* **Garbage Collection:** Deleting expired snapshots decrements `chunks.ref_count`. During idle Phase 2 cycles, packfiles whose live data drops below a fragmentation threshold (e.g., `< 60%` referenced bytes) are rewritten into compacted packfiles and parity is regenerated.

### 8.2 Power-Loss & Crash Safety
* **Phase 1 Crash:** Uncommitted `.hot` segment tails past the last `catalog.db` WAL checkpoint are truncated cleanly on startup; the incomplete snapshot is marked `PARTIAL` and can be resumed using already-hashed records.
* **Phase 2 Crash:** Because `.hot` segments are never deleted until the SQLite atomic extent-swap transaction commits, an interrupted Phase 2 job simply discards incomplete `.pak` files and restarts consolidation from the intact `.hot` segment.
