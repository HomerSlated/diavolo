#!/usr/bin/env python3
"""Test dirstream: rebuild every file from the stream and compare. `make test`.

Runs on a disk filesystem (/var/tmp, or $TEST_DIR) and on tmpfs (/dev/shm),
which has no FIEMAP, so the fallbacks run too.
"""
import collections, filecmp, glob, multiprocessing, os, random, re, shutil, signal, stat, struct, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN, TSAN = HERE + "/build/dirstream", HERE + "/build/dirstream-tsan"
UN, UNTSAN, UNASAN = (HERE + "/build/unstream" + x for x in ("", "-tsan", "-asan"))
os.environ["ASAN_OPTIONS"] = "exitcode=99:allocator_may_return_null=1:detect_leaks=0"   # it exits with its tables
os.environ["UBSAN_OPTIONS"] = "exitcode=99"
fails = checks = 0


def check(what, ok, detail=""):
    global fails, checks
    checks += 1
    if not ok:
        fails += 1
        print(f"FAIL {what} {detail}", flush=True)


def run(args, binary=BIN):
    return subprocess.run([binary, *map(str, args)], capture_output=True, text=True, timeout=120)


def parts(out):
    return [out] if os.path.exists(out) else sorted(glob.glob(glob.escape(out) + ".*"))


def rebuild(src, out, mapfile, zstd=False):
    """'' if the stream holds exactly the regular files of src, else what is wrong."""
    stream = b""
    for p in parts(out):                              # each part must decompress by itself
        data = open(p, "rb").read()
        if zstd:
            r = subprocess.run(["zstd", "-dcq"], input=data, capture_output=True)
            if r.returncode:
                return f"{p} is not a valid .zst file: {r.stderr[:200]}"
            data = r.stdout
        stream += data
    got, end = collections.defaultdict(dict), 0
    for line in open(mapfile, encoding="utf-8", errors="surrogateescape"):
        if line.startswith("#"):
            continue
        soff, foff, n, _, name = line.rstrip("\n").split("\t", 4)
        soff, foff, n = int(soff), int(foff), int(n)
        if soff != end:
            return f"stream gap or overlap at {soff}, expected {end}"
        end += n
        got[re.sub(r"\\x(..)", lambda m: chr(int(m[1], 16)), name)][foff] = stream[soff:soff + n]
    if end != len(stream):
        return f"stream is {len(stream)} bytes, map covers {end}"
    want = {e.name for e in os.scandir(src) if e.is_file(follow_symlinks=False)}
    for name in want:
        data, pos = open(os.path.join(src, name), "rb").read(), 0
        for foff in sorted(got.get(name, {})):
            if foff != pos:
                return f"{name!r}: hole or overlap at {pos}"
            pos += len(got[name][foff])
        if b"".join(got[name][k] for k in sorted(got.get(name, {}))) != data:
            return f"{name!r}: contents differ"
    extra = set(got) - want
    return f"unexpected files {extra}" if extra else ""


def b3sum(src, hashes, n):
    """'' if b3sum itself confirms every line, and there are n of them."""
    lines = open(hashes).read().splitlines()
    if len(lines) != n:
        return f"{len(lines)} hashes, expected {n}"
    r = subprocess.run(["b3sum", "--check", "--quiet", hashes], cwd=src, capture_output=True, text=True)
    return "" if r.returncode == 0 else (r.stdout + r.stderr)[:300]


def same_tree(src, dst):
    """'' if dst has exactly src's regular files: contents, mode and mtime."""
    want = {e.name for e in os.scandir(src) if e.is_file(follow_symlinks=False)}
    if want != set(os.listdir(dst)):
        return f"names differ: {sorted(want ^ set(os.listdir(dst)))[:5]}"
    for n in want:
        a, b = os.stat(f"{src}/{n}"), os.lstat(f"{dst}/{n}")
        if (a.st_mode, a.st_mtime_ns, a.st_size) != (b.st_mode, b.st_mtime_ns, b.st_size):
            return f"{n!r}: mode, time or size differ"
        if not filecmp.cmp(f"{src}/{n}", f"{dst}/{n}", shallow=False):
            return f"{n!r}: contents differ"
    return ""


def b3(data):
    return bytes.fromhex(subprocess.run(["b3sum", "--no-names"], input=data, capture_output=True, check=True).stdout.decode())


HEAD, FILE, PIECE, BLOCK, TRAILER = 56, 72, 12, 12, 96


def reseal(blob, index):
    """The archive with this index instead, and every digest right: a forgery, not damage."""
    off, _ = struct.unpack_from("<QQ", blob, len(blob) - TRAILER + 16)
    t = bytearray(blob[-TRAILER:])
    struct.pack_into("<QQ", t, 16, off, len(index))
    t[32:64] = b3(bytes(index))
    t[64:96] = b3(bytes(t[:64]))
    return blob[:off] + bytes(index) + bytes(t)


def archives(base, src, rnd):
    """dirstream -i, then unstream."""
    nfiles = sum(e.is_file(follow_symlinks=False) for e in os.scandir(src))
    os.chmod(src + "/f0003", 0o4755); os.chmod(src + "/f0004", 0o400); os.utime(src + "/f0005", ns=(1, -1500000001))
    ar, dst = base + "/ar", base + "/dst"

    def clean():
        shutil.rmtree(dst, ignore_errors=True)
        for p in parts(ar):
            os.unlink(p)

    for opts in ([], ["-z", 1], ["-z", 3, "-s", "9M"], ["-s", "5M"], ["-b", "4K", "-m", "20K", "-z", 1, "-s", "2M"], ["-b", "64K", "-B"]):
        for mk, un in ((BIN, UN), (TSAN, UNTSAN)):
            clean()
            what = f"archive {opts} {os.path.basename(un)}"
            r = run(["-i", *opts, src, ar], mk)
            check(what + " made", r.returncode == 0 and "WARNING" not in r.stderr, (r.returncode, r.stderr[:500]))
            r = run(["-T", "-t", 8, ar], un)
            check(what + " -T", r.returncode == 0 and f"{nfiles} files" in r.stdout, (r.returncode, r.stderr[:500]))
            r = run(["-t", 8, ar, dst], un)
            check(what + " restored", r.returncode == 0 and not (why := same_tree(src, dst)), (r.returncode, r.stderr[:500], r.returncode or why))
        if "-z" in opts:                              # the index must not get in the way of plain zstd
            raw = b"".join(subprocess.run(["zstd", "-dcq", p], capture_output=True, check=True).stdout for p in parts(ar))
            run([src, base + "/plain", *[]])
            check(what + " is still .zst", len(raw) == os.path.getsize(base + "/plain"), len(raw))
            os.unlink(base + "/plain")

    clean()
    run(["-i", "-z", 1, "-b", "64K", src, ar])
    r = run(["-H", ar], UN)
    open(base + "/sums", "w").write(r.stdout)
    check("-H", r.returncode == 0 and not (why := b3sum(src, base + "/sums", nfiles)), r.stderr or why)
    r = run(["-l", ar], UN)
    check("-l", r.returncode == 0 and len(r.stdout.splitlines()) == nfiles and "\\x0a" in r.stdout, r.stderr)
    r = run([ar, dst, "f0001", "odd\nname\t\\x41", "edge1048577"], UN)
    check("restore by name", r.returncode == 0 and sorted(os.listdir(dst)) == ["edge1048577", "f0001", "odd\nname\t\\x41"]
          and filecmp.cmp(src + "/edge1048577", dst + "/edge1048577", shallow=False), (r.stderr, r.stdout))
    blocks = int(re.search(r"in (\d+) of", r.stdout)[1])
    check("reads only the blocks it needs", blocks <= 20, r.stdout)
    r = run([ar, dst], UN)
    check("refuses a directory in use", r.returncode == 2 and "not empty" in r.stderr and len(os.listdir(dst)) == 3, r.stderr)
    shutil.rmtree(dst)
    r = run([ar, dst, "f0001", "nope"], UN)
    check("unknown name", r.returncode == 2 and not os.path.exists(dst), r.stderr)
    os.mkdir(dst); os.symlink("/etc/passwd", base + "/ln")
    r = run([base + "/none", dst], UN)
    check("no archive", r.returncode == 2, r.stderr)
    clean()

    # a hole comes back as a hole
    os.mkdir(base + "/hole")
    with open(base + "/hole/h", "wb") as f:
        f.write(b"x"); f.truncate(64 << 20)
    run(["-i", "-z", 1, base + "/hole", ar]); run([ar, dst], UN)
    check("holes", not (why := same_tree(base + "/hole", dst)) and os.stat(dst + "/h").st_blocks * 512 < 4 << 20, why)
    clean()

    # nothing at all, and only empty files
    os.makedirs(base + "/none0"); os.makedirs(base + "/none1"); open(base + "/none1/e", "w").close()
    for d in ("none0", "none1"):
        for z in ([], ["-z", 1]):
            r = run(["-i", *z, f"{base}/{d}", ar]); q = run([ar, dst], UN)
            check(f"{d} {z}", r.returncode == q.returncode == 0 and not (why := same_tree(f"{base}/{d}", dst)), (r.stderr, q.stderr))
            clean()

    # not readable then: listed, flagged, and refused later, while the rest is restored
    if os.getuid():
        os.mkdir(base + "/lock")
        for n in "ab":
            open(f"{base}/lock/{n}", "w").write(n)
        os.chmod(base + "/lock/a", 0)
        r = run(["-i", base + "/lock", ar]); ls = run(["-l", ar], UN).stdout; q = run([ar, dst], UN)
        check("unreadable, recorded", r.returncode == 1 and "a   [not read in full]" in ls and q.returncode == 1
              and "a: was not read" in q.stderr and os.listdir(dst) == ["b"], (r.returncode, ls, q.stderr))
        clean()

    # ---- damage ----
    small = base + "/small"
    os.mkdir(small)
    for i in range(40):
        open(f"{small}/s{i:02}", "wb").write(rnd.randbytes(rnd.randrange(1, 9000)))
    for z in ([], ["-z", 1]):
        clean()
        run(["-i", "-b", "8K", *z, small, ar])
        blob = open(ar, "rb").read()
        ixoff, ixlen = struct.unpack_from("<QQ", blob, len(blob) - TRAILER + 16)

        def attempt(data, binary=UNASAN):
            shutil.rmtree(dst, ignore_errors=True)
            open(ar, "wb").write(data)
            return run([ar, dst], binary)

        seen = set()
        for _ in range(60):                           # any changed byte is noticed, and no wrong file is left behind
            at = rnd.randrange(len(blob)); bad = bytearray(blob); bad[at] ^= 1 << rnd.randrange(8)
            r = attempt(bytes(bad))
            where = "block" if at < ixoff - 8 * bool(z) else "skip" if at < ixoff else "index"
            seen.add(where)
            okay = r.returncode == {"block": 1, "skip": 0, "index": 2}[where]
            wrong = [n for n in (os.listdir(dst) if os.path.isdir(dst) else []) if not filecmp.cmp(f"{small}/{n}", f"{dst}/{n}", shallow=False)]
            check(f"flipped bit in {where} {z}", okay and not wrong, (at, r.returncode, wrong, r.stderr[:300]))
        for cut_at in [0, 1, 50, 95, 96, 97, len(blob) - 1, len(blob) - TRAILER, ixoff] + [rnd.randrange(len(blob)) for _ in range(10)]:
            r = attempt(blob[:cut_at])
            check(f"cut short {z}", r.returncode == 2 and "unstream:" in r.stderr, (cut_at, r.returncode, r.stderr[:200]))
        check(f"junk at the end {z}", attempt(blob + b"x").returncode == 2)

        # ---- forgery: the digests are right, the numbers are not ----
        index = blob[ixoff:ixoff + ixlen]
        nf, np, nb = struct.unpack_from("<QQQ", index, 16)
        check("reseal", reseal(blob, index) == blob)
        f0, p0, b0, n0 = HEAD, HEAD + nf * FILE, HEAD + nf * FILE + np * PIECE, HEAD + nf * FILE + np * PIECE + nb * BLOCK
        def forged(at, fmt, *v):
            x = bytearray(index); struct.pack_into(fmt, x, at, *v); return x
        blk, _, plen = struct.unpack_from("<III", index, p0)
        raw0 = struct.unpack_from("<I", index, b0 + blk * BLOCK + 8)[0]
        extra = bytearray(index[:p0] + struct.pack("<III", blk, 0, 0) + index[p0:])      # one more piece for file 0, of no bytes
        struct.pack_into("<Q", extra, 24, np + 1)
        struct.pack_into("<I", extra, f0 + 16, struct.unpack_from("<I", index, f0 + 16)[0] + 1)
        for name, x in {
            "piece one byte over its block": forged(p0 + 4, "<I", raw0 - plen + 1), "an extra, empty piece": extra,
            "path up": forged(n0, "3s", b"../"), "slash": forged(n0 + 1, "c", b"/"), "NUL in name": forged(n0 + 1, "c", b"\0"),
            "same name twice": forged(n0 + 3, "3s", index[n0:n0 + 3]), "counts wrap": forged(16, "<Q", 1 << 63),
            "more files": forged(16, "<Q", nf + 1), "huge names": forged(40, "<Q", (1 << 64) - 1),
            "piece beyond block": forged(p0 + 4, "<I", 0xfffffff0), "piece in no block": forged(p0, "<I", nb),
            "piece of nothing": forged(p0 + 8, "<I", 0), "file too big": forged(f0, "<Q", 1 << 40),
            "block too big": forged(b0 + 8, "<I", 0xffffffff), "block beyond part": forged(b0 + 4, "<I", 1 << 29),
            "block in no part": forged(b0, "<I", 7), "no name": forged(f0 + 20, "<I", 0), "mode bits": forged(f0 + 24, "<I", 0o100644),
            "other version": forged(8, "<I", 2), "other codec": forged(12, "<I", 9)}.items():
            r = attempt(reseal(blob, x))
            check(f"forged: {name} {z}", r.returncode == 2 and not os.path.exists(dst), (r.returncode, r.stderr[:300]))
        for _ in range(150):                          # whatever the index says: no crash, nothing outside DIR
            x = bytearray(index)
            for _ in range(rnd.choice([1, 1, 2, 5])):
                at = rnd.randrange(len(x) - 4)
                x[at:at + 4] = rnd.choice([rnd.randbytes(4), b"\0" * 4, b"\xff" * 4, struct.pack("<I", rnd.randrange(70))])
            r = attempt(reseal(blob, x))
            check(f"forged at random {z}", r.returncode in (0, 1, 2) and "Sanitizer" not in r.stderr and "runtime error" not in r.stderr, (r.returncode, r.stderr[:600]))
    clean()

    # parts missing or swapped
    run(["-i", "-s", "5M", src, ar])
    ps = parts(ar)
    check("several parts", len(ps) > 2, ps)
    os.rename(ps[-1], base + "/kept")
    check("last part missing", (r := run([ar, dst], UN)).returncode == 2 and "missing" in r.stderr, r.stderr)
    os.rename(base + "/kept", ps[-1]); os.rename(ps[0], base + "/kept")
    check("first part missing", (r := run([ar, dst], UN)).returncode == 2, r.stderr)
    os.rename(base + "/kept", ps[0])
    os.rename(ps[0], base + "/kept"); os.rename(ps[1], ps[0]); os.rename(base + "/kept", ps[1])
    r = run([ar, dst], UN)
    check("parts swapped", r.returncode in (1, 2) and "NOT restored" in r.stderr + "NOT restored" * (r.returncode == 2), r.stderr[:300])
    clean()
    r = run(["-i", "-b", "4K", "-s", "16K", src, ar])
    check("index too big for a part", r.returncode == 2 and "larger -s" in r.stderr and not parts(ar), r.stderr)


def suite(base, what):
    rnd = random.Random(1)
    src = base + "/src"
    os.mkdir(src)
    for i in range(600):
        with open(f"{src}/f{i:04}", "wb") as f:
            f.write(rnd.randbytes(rnd.choice([0, 1, 511, 4095, 4096, 4097, 9000, rnd.randrange(70000)])))
    for n in (1023, 1024, 1025, 2047, 2048, 2049, 3072, 8191, 8193, 65536, 65537, (1 << 20) - 1, 1 << 20, (1 << 20) + 1,
              (1 << 20) + 1024, (2 << 20) + 1, (3 << 20) + 4097, (4 << 20) - 1, 4 << 20, (5 << 20) + 1025):
        with open(f"{src}/edge{n}", "wb") as f:       # around BLAKE3 chunks, pieces and blocks
            f.write(rnd.randbytes(n))
    with open(src + "/big", "wb") as f:
        f.write(rnd.randbytes(9 * 1048576 + 123))
    with open(src + "/sparse", "wb") as f:            # hole, data, hole, data, hole; hundreds of extents
        f.seek(3 << 20); f.write(b"A" * 5000)
        for i in range(300):
            f.seek((5 << 20) + i * 16384); f.write(b"%d" % i * 1000)
        f.truncate(12 << 20)
    with open(src + "/prealloc", "wb") as f:          # allocated but never written: must read as zeros
        f.write(b"x" * 100); f.flush(); 
        try: os.posix_fallocate(f.fileno(), 0, 3 << 20)
        except OSError: pass
    for name in ("odd\nname\t\\x41", "späce é ", "-B", "*"):
        with open(f"{src}/{name}", "wb") as f:
            f.write(name.encode() * 50)
    os.link(src + "/f0007", src + "/hardlink")
    os.symlink("f0001", src + "/symlink"); os.symlink("nowhere", src + "/dangling")
    os.mkfifo(src + "/fifo"); os.mkdir(src + "/sub")
    with open(src + "/sub/not-me", "w") as f:
        f.write("not recursive")

    if what == "archives":
        return archives(base, src, rnd)
    nfiles = sum(e.is_file(follow_symlinks=False) for e in os.scandir(src))
    n = 0
    for opts in ([], ["-B"], ["-t", 1], ["-b", "4K", "-m", "8K"], ["-b", "4K", "-m", "64K", "-s", "1M", "-t", 64],
                 ["-b", "64K", "-m", "128K", "-s", "5M", "-B"], ["-b", "1M", "-s", "1M"], ["-s", "10000001"], ["-b", "12K", "-m", "24K"], ["-b", "32M", "-m", "64M"],
                 ["-z", 1], ["-z", 1, "-B", "-c", 1, "-t", 1], ["-z", 3, "-b", "4K", "-m", "20K", "-c", 5],
                 ["-z", 1, "-b", "4K", "-m", "64K", "-s", "1M", "-c", 40, "-t", 64], ["-z", 9, "-b", "64K", "-m", "1M", "-s", "5M"],
                 ["-z", 1, "-b", "1M", "-m", "5M", "-s", "3G"], ["-z", 1, "-s", "12M"]):
        for binary in (BIN, TSAN):
            n += 1
            out, m = f"{base}/out{n}", f"{base}/map{n}"
            h = f"{base}/hash{n}"
            r = run([*opts, "-M", m, "-H", h, src, out], binary)
            what = f"{os.path.basename(binary)} {opts}"
            check(what, r.returncode == 0 and "WARNING" not in r.stderr, f"rc={r.returncode} {r.stderr[:600]}")
            if r.returncode == 0:
                check(what + " contents", not (why := rebuild(src, out, m, "-z" in opts)), why)
                check(what + " hashes", not (why := b3sum(src, h, nfiles)), why)
                if "-s" in opts:
                    s = opts[opts.index("-s") + 1]
                    lim, sizes = int(s.rstrip("MG")) << {"M": 20, "G": 30}.get(s[-1], 0), [os.path.getsize(p) for p in parts(out)]
                    b = opts[opts.index("-b") + 1] if "-b" in opts else "4M"
                    most = (int(b[:-1]) << {"K": 10, "M": 20}[b[-1]]) * 1.01 + 8192      # a part ends between blocks
                    check(what + " split", all(lim - most <= z <= lim for z in sizes[:-1]) and 0 < sizes[-1] <= lim and (len(sizes) > 1) == (s != "3G"), sizes)
            for p in parts(out) + [m, h]:
                if os.path.exists(p):
                    os.unlink(p)

    os.mkdir(base + "/empty")
    r = run([base + "/empty", base + "/e"])
    check("empty dir", r.returncode == 0 and os.path.getsize(base + "/e") == 0, r.stderr)
    r = run(["-z", 1, base + "/empty", base + "/ez"])
    check("empty dir, -z", r.returncode == 0 and os.path.getsize(base + "/ez") == 0, r.stderr)

    # might need two parts, turns out to need one: gets the plain name
    os.mkdir(base + "/soft")
    with open(base + "/soft/zeros", "wb") as f:
        f.write(bytes(20 << 20))
    r = run(["-z", 1, "-s", "8M", base + "/soft", base + "/one"])
    check("one part after all", r.returncode == 0 and parts(base + "/one") == [base + "/one"] and not glob.glob(base + "/one.*"), (r.stderr, r.stdout))
    r = run(["-z", 1, src, "/dev/null"])
    check("/dev/null, -z", r.returncode == 0 and "discarded; zstd" in r.stdout, r.stderr)
    r = run([src, "/dev/null"])
    check("/dev/null", r.returncode == 0 and "discarded" in r.stdout and not os.path.isfile("/dev/null"), r.stderr)

    open(base + "/exists", "w").write("keep me")
    r = run([src, base + "/exists"])
    check("refuses an existing output", r.returncode == 2 and open(base + "/exists").read() == "keep me", r.stderr)
    open(base + "/p.002", "w").write("keep me")
    r = run(["-b", "4K", "-s", "1M", src, base + "/p"])
    check("refuses an existing part", r.returncode == 2 and open(base + "/p.002").read() == "keep me", r.stderr)
    check("and removes its own parts", parts(base + "/p") == [base + "/p.002"], parts(base + "/p"))
    r = run(["-H", base + "/exists", src, base + "/x"])
    check("refuses an existing hash file", r.returncode == 2 and open(base + "/exists").read() == "keep me" and not parts(base + "/x"), r.stderr)
    r = run([base + "/nodir", base + "/x"])
    check("missing input", r.returncode == 2 and not os.path.exists(base + "/x"), r.stderr)
    r = run([src, base + "/nodir/x"])
    check("missing output dir", r.returncode == 2, r.stderr)
    for bad in (["-b", "5000"], ["-b", "0"], ["-b", "-4K"], ["-s", "3M"], ["-m", "4M"], ["-t", "0"], ["-b", "4KK"], ["-Z"], ["-z", "0"], ["-z", "20"], ["-z", "x"],
                ["-c", "4"], ["-z", "1", "-c", "0"], ["-z", "1", "-m", "16M"], ["-z", "1", "-s", "4M"]):
        r = run([*bad, src, base + "/x"])
        check(f"refuses {bad}", r.returncode == 2 and not os.path.exists(base + "/x"), r.stderr)

    # output inside the input directory: must not read itself
    inside = base + "/inside"
    os.mkdir(inside); open(inside + "/a", "wb").write(b"a" * 100000)
    r = run([inside, inside + "/out"])
    check("output inside input", r.returncode == 0 and open(inside + "/out", "rb").read() == b"a" * 100000, r.stderr)

    # a file we may not read is named, and the rest still arrives
    if os.getuid():
        os.chmod(inside + "/out", 0)
        r = run(["-H", base + "/ph", inside, base + "/part"])
        check("unreadable file has no hash", not (why := b3sum(inside, base + "/ph", 1)), why)
        check("unreadable file", r.returncode == 1 and "out: Permission denied" in r.stderr and os.path.getsize(base + "/part") == 100000, r.stderr)

    # too big for the disk: refused before anything is written
    os.mkdir(base + "/huge")
    with open(base + "/huge/h", "wb") as f:
        f.truncate(1 << 41)
    r = run([base + "/huge", base + "/h"])
    check("no room", r.returncode == 2 and "free" in r.stderr and not parts(base + "/h"), r.stderr)

    # shrinks after the plan is made: named, zero-filled, and the length still right
    with open(base + "/huge/h", "wb") as f:
        f.truncate(1 << 30)
    open(base + "/huge/fine", "w").write("fine")
    p = subprocess.Popen([BIN, "-H", base + "/sh", "-m", "8M", base + "/huge", base + "/s"], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    while not parts(base + "/s") and p.poll() is None:
        pass
    os.truncate(base + "/huge/h", 1000)
    err = p.communicate()[1]
    check("shrinking file", p.returncode == 1 and "h: shrank" in err and os.path.getsize(base + "/s") == (1 << 30) + 4, (p.returncode, err[:200]))
    check("shrinking file has no hash", not (why := b3sum(base + "/huge", base + "/sh", 1)), why)
    os.unlink(base + "/huge/fine")
    os.unlink(base + "/s")

    # interrupted: the parts go away
    with open(base + "/huge/h", "wb") as f:
        f.truncate(2 << 30)
    p = subprocess.Popen([BIN, "-H", base + "/kh", "-M", base + "/km", "-s", "64M", base + "/huge", base + "/k"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(2000):
        if parts(base + "/k") or p.poll() is not None:
            break
        time.sleep(0.001)
    seen = p.poll() is None
    p.send_signal(signal.SIGINT)
    check("interrupt", p.wait() == 130 and seen and not parts(base + "/k") and not glob.glob(base + "/k[hm]"), (p.returncode, seen, parts(base + "/k")))


def main(job):
    where, what = job
    d = tempfile.mkdtemp(prefix="dirstream-test-", dir=where)
    try:
        suite(d, what)
    finally:
        shutil.rmtree(d)
    return checks, fails


if __name__ == "__main__":
    disk = os.environ.get("TEST_DIR", "/var/tmp")
    with multiprocessing.Pool(4) as pool:
        res = pool.map(main, [(d, w) for d in (disk, "/dev/shm") for w in ("streams", "archives")], chunksize=1)
    checks, fails = map(sum, zip(*res))
    print(f"{checks - fails} of {checks} checks passed")
    sys.exit(fails > 0)
