#!/usr/bin/env python3
"""Test dirstream: rebuild every file from the stream and compare. `make test`.

Runs on a disk filesystem (/var/tmp, or $TEST_DIR) and on tmpfs (/dev/shm),
which has no FIEMAP, so the fallbacks run too.
"""
import collections, glob, multiprocessing, os, random, re, shutil, signal, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
BIN, TSAN = HERE + "/build/dirstream", HERE + "/build/dirstream-tsan"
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


def suite(base):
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


def main(where):
    d = tempfile.mkdtemp(prefix="dirstream-test-", dir=where)
    try:
        suite(d)
    finally:
        shutil.rmtree(d)
    return checks, fails


if __name__ == "__main__":
    with multiprocessing.Pool(2) as pool:
        res = pool.map(main, (os.environ.get("TEST_DIR", "/var/tmp"), "/dev/shm"), chunksize=1)
    checks, fails = map(sum, zip(*res))
    print(f"{checks - fails} of {checks} checks passed")
    sys.exit(fails > 0)
