import base64
import concurrent.futures
import glob
import hashlib
import os
import pathlib
import sys
import tempfile

# If running from the source checkout without an in-place compiled extension,
# avoid shadowing the pip-installed package in site-packages.
_HERE = os.path.dirname(os.path.abspath(__file__))
if not glob.glob(os.path.join(_HERE, "blitzb64", "_blitzb64*.pyd")) and not glob.glob(os.path.join(_HERE, "blitzb64", "_blitzb64*.so")):
    sys.path = [p for p in sys.path if os.path.abspath(p or os.getcwd()) != _HERE]

import blitzb64

PHOTO_PATH = r"c:\Users\sohan\OneDrive\Desktop\base6\photo.jpg"
VIDEO_PATH = r"C:\Users\sohan\Downloads\Recording 2026-10-03 213719.mp4"


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(4 * 1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def test_simd_info():
    info = blitzb64.simd_info()
    assert isinstance(info, dict)
    assert info["active_isa"] in {"avx512_vbmi", "avx2", "ssse3", "neon", "scalar"}
    assert info["hardware_threads"] >= 1
    assert info["allowed_cpus"] >= 1
    assert info["available_memory_bytes"] > 0
    print("simd_info:", info)


def test_exhaustive_small_and_buffer_types():
    for size in range(257):
        data = os.urandom(size)
        exp_std = base64.b64encode(data)
        got_std = blitzb64.b64encode(data)
        assert got_std == exp_std, f"std encode mismatch at size {size}"
        assert blitzb64.b64decode(got_std) == data, f"std decode mismatch at size {size}"
        assert blitzb64.standard_b64encode(data) == exp_std
        assert blitzb64.standard_b64decode(got_std) == data

        exp_url = base64.urlsafe_b64encode(data)
        got_url = blitzb64.urlsafe_b64encode(data)
        assert got_url == exp_url, f"url encode mismatch at size {size}"
        assert blitzb64.urlsafe_b64decode(got_url) == data, f"url decode mismatch at size {size}"

    # Buffer types: bytearray, memoryview, ASCII str decode
    sample = b"BlitzB64-Buffer-Check-123!"
    ba = bytearray(sample)
    mv = memoryview(sample)
    assert blitzb64.b64encode(ba) == blitzb64.b64encode(mv) == base64.b64encode(sample)
    enc_str = base64.b64encode(sample).decode("ascii")
    assert blitzb64.b64decode(enc_str) == sample
    assert blitzb64.b64decode(memoryview(base64.b64encode(sample))) == sample


def test_multithread_thresholds_and_thread_counts():
    for size in [256 * 1024 - 1, 256 * 1024, 256 * 1024 + 1, 512 * 1024 + 3, 1024 * 1024 + 17]:
        data = os.urandom(size)
        exp_std = base64.b64encode(data)
        exp_url = base64.urlsafe_b64encode(data)
        for threads in (0, 1, 2, 4, 8):
            enc = blitzb64.b64encode(data, threads=threads)
            assert enc == exp_std
            assert blitzb64.b64decode(enc, threads=threads) == data
            uenc = blitzb64.urlsafe_b64encode(data, threads=threads)
            assert uenc == exp_url
            assert blitzb64.urlsafe_b64decode(uenc, threads=threads) == data
            assert blitzb64.b64decode(uenc, urlsafe=True, threads=threads) == data


def test_strict_validation_errors():
    valid_std = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/")
    valid_url = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")

    for b in range(256):
        if b not in valid_std:
            for pos in (0, 31, 35, 63):
                if b == ord("=") and pos == 63:
                    continue
                buf = bytearray(b"A" * 64)
                buf[pos] = b
                try:
                    blitzb64.b64decode(bytes(buf), validate=True)
                    raise AssertionError(f"Expected ValueError for std byte {b:#x} at pos {pos}")
                except ValueError:
                    pass
        if b not in valid_url:
            for pos in (0, 31, 35, 63):
                if b == ord("=") and pos == 63:
                    continue
                buf = bytearray(b"A" * 64)
                buf[pos] = b
                try:
                    blitzb64.b64decode(bytes(buf), urlsafe=True, validate=True)
                    raise AssertionError(f"Expected ValueError for url byte {b:#x} at pos {pos}")
                except ValueError:
                    pass

    # Bad length (not multiple of 4)
    for bad in (b"A", b"AB", b"ABC", b"AAAAA"):
        try:
            blitzb64.b64decode(bad, validate=True)
            raise AssertionError(f"Expected ValueError for bad length {bad!r}")
        except ValueError:
            pass

    # Bad padding patterns
    for bad in (b"====", b"A===", b"AA=A", b"AA=a"):
        try:
            blitzb64.b64decode(bad, validate=True)
            raise AssertionError(f"Expected ValueError for bad padding {bad!r}")
        except ValueError:
            pass

    # Mid-stream '=' across multithreaded boundary
    big = bytearray(blitzb64.b64encode(os.urandom(600 * 1024)))
    big[(len(big) // 8) - 1] = ord("=")
    try:
        blitzb64.b64decode(bytes(big), validate=True)
        raise AssertionError("Expected ValueError for mid-stream '='")
    except ValueError:
        pass


def test_mime_and_whitespace_nonstrict():
    # Small (< 64 KiB), medium (64..512 KiB), and large parallel (> 512 KiB)
    for sz in [100, 300 * 1024 + 5, 1024 * 1024, 1024 * 1024 + 1, 1024 * 1024 + 2]:
        raw = os.urandom(sz)
        wrapped_lf = base64.encodebytes(raw)
        wrapped_crlf = wrapped_lf.replace(b"\n", b"\r\n")
        assert blitzb64.b64decode(wrapped_lf, validate=False) == raw
        assert blitzb64.b64decode(wrapped_crlf, validate=False) == raw


def test_synthetic_file_apis_and_error_cleanup():
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = pathlib.Path(tmp)
        for idx, payload in enumerate([b"", b"hello", os.urandom(12345), os.urandom(700 * 1024 + 7)]):
            p_in = tmp_path / f"in_{idx}.bin"
            p_b64 = tmp_path / f"mid_{idx}.b64"
            p_out = tmp_path / f"out_{idx}.bin"
            p_in.write_bytes(payload)

            n_b64 = blitzb64.file_to_base64(p_in, p_b64)
            b64_disk = p_b64.read_bytes()
            assert n_b64 == len(b64_disk) == len(base64.b64encode(payload))
            assert b64_disk == base64.b64encode(payload)

            n_out = blitzb64.base64_to_file(p_b64, p_out)
            out_disk = p_out.read_bytes()
            assert n_out == len(out_disk) == len(payload)
            assert out_disk == payload

            assert blitzb64.file_to_b64_bytes(p_in) == b64_disk
            b64_str_auto = blitzb64.file_to_base64(p_in)
            assert isinstance(b64_str_auto, str) and b64_str_auto == b64_disk.decode("ascii")
            assert blitzb64.file_to_base64(p_in, as_text=False) == b64_disk
            assert blitzb64.file_to_b64_str(p_in) == b64_str_auto
            assert blitzb64.b64encode_str(payload) == b64_str_auto

            p_out2 = tmp_path / f"out2_{idx}.bin"
            assert blitzb64.b64_bytes_to_file(b64_disk, p_out2) == len(payload)
            assert p_out2.read_bytes() == payload

            p_out3 = tmp_path / f"out3_{idx}.bin"
            assert blitzb64.b64_str_to_file(b64_str_auto, p_out3) == len(payload)
            assert p_out3.read_bytes() == payload
            assert blitzb64.b64_bytes_to_file(b64_str_auto, p_out3) == len(payload)
            assert p_out3.read_bytes() == payload

            # Primary two-function string workflow: file_to_base64(path) -> str -> base64_to_file(str, out)
            p_out4 = tmp_path / f"out4_{idx}.bin"
            assert blitzb64.base64_to_file(b64_str_auto, p_out4) == len(payload)
            assert p_out4.read_bytes() == payload

        # MIME wrapped file -> binary file
        raw = os.urandom(800 * 1024 + 1)
        p_mime = tmp_path / "mime.b64"
        p_mime_out = tmp_path / "mime_out.bin"
        p_mime.write_bytes(base64.encodebytes(raw))
        assert blitzb64.base64_to_file(p_mime, p_mime_out, ignore_whitespace=True) == len(raw)
        assert p_mime_out.read_bytes() == raw

        # Invalid base64 file must raise ValueError and not leave partial output
        p_bad = tmp_path / "bad.b64"
        p_bad_out = tmp_path / "bad_out.bin"
        p_bad.write_bytes(b"A" * (300 * 1024) + b"!!!!")
        try:
            blitzb64.base64_to_file(p_bad, p_bad_out, validate=True)
            raise AssertionError("Expected ValueError for invalid base64 file")
        except ValueError:
            assert not p_bad_out.exists(), "Corrupt output file was not cleaned up"

        # Invalid base64 string must raise ValueError (not FileNotFoundError) and clean up output
        p_bad_str_out = tmp_path / "bad_str_out.bin"
        try:
            blitzb64.base64_to_file("not_valid_b64!!!!", p_bad_str_out, validate=True)
            raise AssertionError("Expected ValueError for invalid base64 string")
        except ValueError:
            assert not p_bad_str_out.exists(), "Corrupt output file was not cleaned up"

        # Missing input file must raise OSError
        try:
            blitzb64.file_to_base64(tmp_path / "does_not_exist.bin", tmp_path / "x.b64")
            raise AssertionError("Expected OSError for missing input file")
        except OSError:
            pass

        # Same-file src == dst must raise ValueError and leave file intact
        p_same = tmp_path / "same.bin"
        same_data = base64.b64encode(b"do-not-truncate-me!" * 100)
        p_same.write_bytes(same_data)
        try:
            blitzb64.file_to_base64(p_same, p_same)
            raise AssertionError("Expected ValueError for same-file encode")
        except ValueError:
            assert p_same.read_bytes() == same_data, "same-file encode modified input!"
        try:
            blitzb64.base64_to_file(p_same, p_same)
            raise AssertionError("Expected ValueError for same-file decode")
        except ValueError:
            assert p_same.read_bytes() == same_data, "same-file decode modified input!"

        # Directory path must raise OSError
        for fn in (blitzb64.file_to_base64, blitzb64.base64_to_file):
            try:
                fn(tmp_path, tmp_path / "dir_out.bin")
                raise AssertionError("Expected OSError when input path is a directory")
            except OSError:
                pass


def test_os_concurrency_and_resource_stress():
    # Excessive / clamped thread arguments must never crash or fail to launch
    big = os.urandom(600 * 1024 + 5)
    exp = base64.b64encode(big)
    for req_t in (-5, 0, 1, 64, 1024):
        enc = blitzb64.b64encode(big, threads=req_t)
        assert enc == exp
        assert blitzb64.b64decode(enc, threads=req_t) == big
        assert blitzb64.b64decode(enc, validate=False, threads=req_t) == big

    # Multi-Python-thread stress test exercising nested C++ threadpool + GIL release + file ops
    def worker(wid: int):
        rng_payload = os.urandom(400 * 1024 + wid)
        expected_b64 = base64.b64encode(rng_payload)
        expected_mime = base64.encodebytes(rng_payload)

        with tempfile.TemporaryDirectory() as tmp:
            p_raw = os.path.join(tmp, f"raw_{wid}.bin")
            p_b64 = os.path.join(tmp, f"enc_{wid}.b64")
            p_dec = os.path.join(tmp, f"dec_{wid}.bin")
            p_mime = os.path.join(tmp, f"mime_{wid}.b64")
            p_mdec = os.path.join(tmp, f"mdec_{wid}.bin")

            for _ in range(4):
                got_enc = blitzb64.b64encode(rng_payload, threads=0)
                assert got_enc == expected_b64
                assert blitzb64.b64decode(got_enc, threads=0) == rng_payload
                assert blitzb64.b64decode(expected_mime, validate=False, threads=0) == rng_payload

                with open(p_raw, "wb") as f:
                    f.write(rng_payload)
                assert blitzb64.file_to_base64(p_raw, p_b64, threads=0) == len(expected_b64)
                assert blitzb64.base64_to_file(p_b64, p_dec, threads=0) == len(rng_payload)
                with open(p_dec, "rb") as f:
                    assert f.read() == rng_payload

                with open(p_mime, "wb") as f:
                    f.write(expected_mime)
                assert blitzb64.base64_to_file(p_mime, p_mdec, validate=False, threads=0) == len(rng_payload)
                with open(p_mdec, "rb") as f:
                    assert f.read() == rng_payload

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        futures = [pool.submit(worker, i) for i in range(8)]
        for fut in futures:
            fut.result()
    print("Concurrency stress test OK (8 Python threads x C++ parallel pool)!")


def test_streaming_iterators_and_errors():
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = pathlib.Path(tmp)
        for idx, payload in enumerate([b"", os.urandom(17), os.urandom(750_001), os.urandom(3 * 1024 * 1024 + 5)]):
            src = tmp_path / f"s_{idx}.bin"
            src.write_bytes(payload)
            expected_b64 = base64.b64encode(payload)

            # iter_file_to_base64 (str & bytes, unaligned chunk_bytes)
            str_chunks = list(blitzb64.iter_file_to_base64(src, chunk_bytes=100_000, as_text=True))
            bytes_chunks = list(blitzb64.iter_file_to_base64(src, chunk_bytes=250_001, as_text=False))
            assert "".join(str_chunks).encode("ascii") == expected_b64
            assert b"".join(bytes_chunks) == expected_b64

            # Re-slice into awkward 7-byte chunks and decode via b64_stream_to_file
            joined = expected_b64.decode("ascii")
            irregular = [joined[i : i + 7] for i in range(0, len(joined), 7)]
            dst = tmp_path / f"dst_{idx}.bin"
            written = blitzb64.b64_stream_to_file(irregular, dst)
            assert written == len(payload)
            assert dst.read_bytes() == payload

        # URL-safe + MIME whitespace split across chunks
        raw = os.urandom(200_000 + 2)
        mime_b64 = base64.encodebytes(raw)
        mime_chunks = [mime_b64[i : i + 13] for i in range(0, len(mime_b64), 13)]
        dst_mime = tmp_path / "mime_stream.bin"
        assert blitzb64.b64_stream_to_file(mime_chunks, dst_mime, ignore_whitespace=True) == len(raw)
        assert dst_mime.read_bytes() == raw

        # Strict error mid-stream must clean up partial file
        bad_dst = tmp_path / "bad_stream.bin"
        try:
            blitzb64.b64_stream_to_file([b"QUJDREV=", b"QUJD"], bad_dst, validate=True)
            raise AssertionError("Expected ValueError for data after '=' padding")
        except ValueError:
            assert not bad_dst.exists(), "Corrupt streamed output was not cleaned up"


def test_global_resource_governor_and_heavy_burst():
    try:
        cfg = blitzb64.set_limits(max_memory_bytes=64 * 1024 * 1024, max_workers=4, max_concurrent_jobs=3)
        assert cfg["max_memory_bytes"] == 64 * 1024 * 1024
        assert cfg["max_workers"] == 4
        assert cfg["max_concurrent_jobs"] == 3

        payload = os.urandom(2 * 1024 * 1024 + 3)
        expected = base64.b64encode(payload)

        with tempfile.TemporaryDirectory() as tmp:
            def burst_job(i: int):
                p_in = os.path.join(tmp, f"in_{i}.bin")
                p_out = os.path.join(tmp, f"out_{i}.b64")
                with open(p_in, "wb") as f:
                    f.write(payload)
                assert blitzb64.file_to_base64(p_in, p_out) == len(expected)
                enc_mem = blitzb64.b64encode(payload)
                assert enc_mem == expected

            with concurrent.futures.ThreadPoolExecutor(max_workers=24) as pool:
                futs = [pool.submit(burst_job, i) for i in range(32)]
                for fut in futs:
                    fut.result()

        stats = blitzb64.resource_stats()
        assert stats["active_heavy_jobs"] == 0, f"Leak in active_heavy_jobs: {stats}"
        assert stats["reserved_memory_bytes"] == 0, f"Leak in reserved_memory_bytes: {stats}"
        assert stats["reserved_mmap_bytes"] == 0, f"Leak in reserved_mmap_bytes: {stats}"
        assert stats["active_extra_workers"] == 0, f"Leak in active_extra_workers: {stats}"
        print("Global resource governor burst test OK (32 jobs x 24 threads):", stats)
    finally:
        reset = blitzb64.set_limits(max_memory_bytes=None, max_workers=None, max_concurrent_jobs=None)
        assert reset["max_memory_bytes"] == 0


def _verify_real_file(label: str, path: str):
    if not os.path.exists(path):
        print(f"SKIP {label} (not found: {path})")
        return
    orig_size = os.path.getsize(path)
    orig_sha = sha256_file(path)
    expected_b64_len = ((orig_size + 2) // 3) * 4

    with tempfile.TemporaryDirectory() as tmp:
        p_b64 = os.path.join(tmp, "out.b64")
        p_dec = os.path.join(tmp, "dec.bin")
        p_ub64 = os.path.join(tmp, "out_url.b64")
        p_udec = os.path.join(tmp, "dec_url.bin")

        # 1. Standard File <-> File
        n1 = blitzb64.file_to_base64(path, p_b64)
        n2 = blitzb64.base64_to_file(p_b64, p_dec)
        assert n1 == expected_b64_len, f"{label} b64 size mismatch: {n1} != {expected_b64_len}"
        assert n2 == orig_size, f"{label} dec size mismatch: {n2} != {orig_size}"
        assert sha256_file(p_dec) == orig_sha, f"{label} standard file round-trip SHA mismatch"

        # 2. URL-safe File <-> File
        nu1 = blitzb64.file_to_base64(path, p_ub64, urlsafe=True)
        nu2 = blitzb64.base64_to_file(p_ub64, p_udec, urlsafe=True)
        assert nu1 == expected_b64_len
        assert nu2 == orig_size
        assert sha256_file(p_udec) == orig_sha, f"{label} urlsafe file round-trip SHA mismatch"

        # 3. File <-> Python bytes helpers
        b64_bytes = blitzb64.file_to_b64_bytes(path)
        assert len(b64_bytes) == expected_b64_len
        p_b2f = os.path.join(tmp, "from_bytes.bin")
        nb2f = blitzb64.b64_bytes_to_file(b64_bytes, p_b2f)
        assert nb2f == orig_size
        assert sha256_file(p_b2f) == orig_sha, f"{label} bytes-to-file SHA mismatch"

        # 4. Constant-memory streaming iterators (file -> chunks -> file)
        p_stream = os.path.join(tmp, "from_stream.bin")
        n_stream = blitzb64.b64_stream_to_file(
            blitzb64.iter_file_to_base64(path, as_text=False),
            p_stream,
        )
        assert n_stream == orig_size
        assert sha256_file(p_stream) == orig_sha, f"{label} stream round-trip SHA mismatch"

        # 5. Primary two-function workflow: file_to_base64(path) -> str -> base64_to_file(b64_str, path)
        b64_str = blitzb64.file_to_base64(path)
        assert isinstance(b64_str, str) and len(b64_str) == expected_b64_len
        p_s2f = os.path.join(tmp, "from_primary_str.bin")
        assert blitzb64.base64_to_file(b64_str, p_s2f) == orig_size
        assert sha256_file(p_s2f) == orig_sha, f"{label} primary str round-trip SHA mismatch"

        print(
            f"{label} OK! size={orig_size:,} B (mod 3={orig_size % 3}), "
            f"b64={n1:,} B, sha256={orig_sha}"
        )


def test_real_media_files():
    _verify_real_file("photo.jpg (100 MiB)", PHOTO_PATH)
    _verify_real_file("Recording MP4 (283 MiB)", VIDEO_PATH)


if __name__ == "__main__":
    test_simd_info()
    test_exhaustive_small_and_buffer_types()
    test_multithread_thresholds_and_thread_counts()
    test_strict_validation_errors()
    test_mime_and_whitespace_nonstrict()
    test_synthetic_file_apis_and_error_cleanup()
    test_streaming_iterators_and_errors()
    test_os_concurrency_and_resource_stress()
    test_global_resource_governor_and_heavy_burst()
    test_real_media_files()
    print("ALL TESTS PASSED!")
