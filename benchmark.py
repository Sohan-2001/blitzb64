import base64
import gc
import hashlib
import os
import sys
import tempfile
import time

import blitzb64
import fastpybase64
import pybase64

PHOTO_PATH = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "photo.jpg"))
VIDEO_PATH = r"C:\Users\sohan\Downloads\Recording 2026-10-03 213719.mp4"


def bench(fn, runs=5):
    times = []
    res = None
    for _ in range(runs):
        res = None
        gc.collect()
        t0 = time.perf_counter()
        res = fn()
        t1 = time.perf_counter()
        times.append(t1 - t0)
    return min(times), sorted(times)[len(times) // 2], res


def fmt(name, best, med, nbytes):
    gib = nbytes / (1024 ** 3)
    print(f"  {name:34s} | best={best*1000:7.2f} ms | median={med*1000:7.2f} ms | {gib/best:6.2f} GiB/s", flush=True)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(4 * 1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def bench_file(label, path, runs=5):
    if not os.path.exists(path):
        print(f"\n[SKIP] {label} not found at {path}", flush=True)
        return

    raw_len = os.path.getsize(path)
    raw_sha = sha256_file(path)
    print(f"\n============================================================", flush=True)
    print(f"Target: {label} ({raw_len:,} bytes = {raw_len/(1024**2):.2f} MiB, mod 3 = {raw_len % 3})", flush=True)
    print(f"SHA-256: {raw_sha}", flush=True)
    print(f"============================================================", flush=True)

    fastpybase64.set_exact_sizing(True)

    with open(path, "rb") as f:
        raw_data = f.read()

    # Warmup
    _ = pybase64.b64encode(raw_data[:1024 * 1024])
    _ = fastpybase64.b64encode(raw_data[:1024 * 1024])
    _ = blitzb64.b64encode(raw_data[:1024 * 1024])

    print("\n--- In-Memory Encode ---", flush=True)
    b64_data = None
    for name, fn, r in [
        ("stdlib base64.b64encode", lambda: base64.b64encode(raw_data), 2),
        ("pybase64.b64encode", lambda: pybase64.b64encode(raw_data), runs),
        ("fastpybase64.b64encode", lambda: fastpybase64.b64encode(raw_data), runs),
        ("blitzb64.b64encode", lambda: blitzb64.b64encode(raw_data), runs),
    ]:
        b, m, res = bench(fn, runs=r)
        fmt(name, b, m, raw_len)
        b64_data = res
        del res
        gc.collect()

    del raw_data
    gc.collect()

    print("\n--- In-Memory Decode ---", flush=True)
    for name, fn, r in [
        ("stdlib base64.b64decode", lambda: base64.b64decode(b64_data), 2),
        ("pybase64.b64decode(val=True)", lambda: pybase64.b64decode(b64_data, validate=True), runs),
        ("fastpybase64.b64decode", lambda: fastpybase64.b64decode(b64_data), runs),
        ("blitzb64.b64decode(val=True)", lambda: blitzb64.b64decode(b64_data, validate=True), runs),
    ]:
        b, m, dec = bench(fn, runs=r)
        assert len(dec) == raw_len
        del dec
        gc.collect()
        fmt(name, b, m, raw_len)

    with tempfile.TemporaryDirectory() as tmp:
        b64_path = os.path.join(tmp, "encoded.b64")
        out_path = os.path.join(tmp, "decoded.bin")

        def py_file_to_b64(enc_fn):
            with open(path, "rb") as fin:
                d = fin.read()
            out = enc_fn(d)
            del d
            with open(b64_path, "wb") as fout:
                fout.write(out)

        def py_b64_to_file(dec_fn):
            with open(b64_path, "rb") as fin:
                d = fin.read()
            out = dec_fn(d)
            del d
            with open(out_path, "wb") as fout:
                fout.write(out)

        print("\n--- File -> Base64 File ---", flush=True)
        for name, fn, r in [
            ("stdlib base64 (read+enc+write)", lambda: py_file_to_b64(base64.b64encode), 1),
            ("pybase64 (read+enc+write)", lambda: py_file_to_b64(pybase64.b64encode), runs),
            ("fastpybase64 (read+enc+write)", lambda: py_file_to_b64(fastpybase64.b64encode), runs),
            ("blitzb64.file_to_base64", lambda: blitzb64.file_to_base64(path, b64_path), runs),
        ]:
            b, m, _ = bench(fn, runs=r)
            fmt(name, b, m, raw_len)

        print("\n--- Base64 File -> Binary File ---", flush=True)
        for name, fn, r in [
            ("stdlib base64 (read+dec+write)", lambda: py_b64_to_file(base64.b64decode), 1),
            ("pybase64 (read+dec+write)", lambda: py_b64_to_file(lambda d: pybase64.b64decode(d, validate=True)), runs),
            ("fastpybase64 (read+dec+write)", lambda: py_b64_to_file(fastpybase64.b64decode), runs),
            ("blitzb64.base64_to_file", lambda: blitzb64.base64_to_file(b64_path, out_path), runs),
        ]:
            b, m, _ = bench(fn, runs=r)
            fmt(name, b, m, raw_len)
        assert sha256_file(out_path) == raw_sha

        print("\n--- File <-> Python bytes Helpers ---", flush=True)
        def fp_read_enc():
            with open(path, "rb") as f:
                return fastpybase64.b64encode(f.read())
        b, m, _ = bench(fp_read_enc, runs=runs)
        fmt("fastpybase64 (open.read + enc)", b, m, raw_len)
        b, m, _ = bench(lambda: blitzb64.file_to_b64_bytes(path), runs=runs)
        fmt("blitzb64.file_to_b64_bytes", b, m, raw_len)

        def fp_dec_write():
            out = fastpybase64.b64decode(b64_data)
            with open(out_path, "wb") as f:
                f.write(out)
        b, m, _ = bench(fp_dec_write, runs=runs)
        fmt("fastpybase64 (dec + open.write)", b, m, raw_len)
        b, m, _ = bench(lambda: blitzb64.b64_bytes_to_file(b64_data, out_path), runs=runs)
        fmt("blitzb64.b64_bytes_to_file", b, m, raw_len)

    del b64_data
    gc.collect()

    if raw_len <= 150 * 1024 * 1024:
        with open(path, "rb") as f:
            mime = base64.encodebytes(f.read())
        print("\n--- MIME Line-Wrapped Decode (\\n every 76 chars) ---", flush=True)
        b, m, _ = bench(lambda: fastpybase64.b64decode(mime), runs=runs)
        fmt("fastpybase64.b64decode (MIME)", b, m, raw_len)
        b, m, _ = bench(lambda: blitzb64.b64decode(mime, validate=False), runs=runs)
        fmt("blitzb64.b64decode (MIME)", b, m, raw_len)
        del mime
        gc.collect()


def main():
    print(f"Python       : {sys.version.split()[0]}", flush=True)
    print(f"pybase64     : {pybase64.__version__} ({pybase64._get_simd_name(pybase64._get_simd_flags_runtime())})", flush=True)
    print(f"fastpybase64 : {fastpybase64.__version__} (simdutf {fastpybase64.simdutf_version}, {fastpybase64.get_implementation()})", flush=True)
    print(f"blitzb64     : {blitzb64.__version__} ({blitzb64.simd_info()})", flush=True)

    bench_file("100 MiB Image (photo.jpg)", PHOTO_PATH, runs=5)
    bench_file("283 MiB Video (Recording MP4)", VIDEO_PATH, runs=3)


if __name__ == "__main__":
    main()
